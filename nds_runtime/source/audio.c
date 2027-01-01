// Affinity NDS — audio (Phase 1).
//
// Replaces the entire GBA mixer (mixer_fast.s + ~800 lines of chunked-mix,
// Timer1 IRQ, FIFO A/B DMA, __isr_table hack) with libnds calls. ARM7 owns
// audio; ARM9 just schedules notes.

#include "affinity.h"
#include "mapdata.h"
#include <nds/arm9/sound.h>

#ifndef AFN_HAS_SOUND
// Project has no sound — keep symbols defined so script bodies / main.c link.
void afn_audio_init(void) {}
void afn_audio_tick(void) {}
void afn_play_sound(int id) { (void)id; }
void afn_stop_sound(void) {}
void afn_stop_sfx_sample(int smpIdx) { (void)smpIdx; }
void afn_play_sfx(int smpIdx, int gain, int fifo) { (void)smpIdx; (void)gain; (void)fifo; }
void afn_trigger_sample(int smpIdx, int note, int vel, int dur, int ch) {
    (void)smpIdx; (void)note; (void)vel; (void)dur; (void)ch;
}

int snd_seq_active = -1;
int snd_seq_tick = 0;
int snd_seq_next = 0;
#else

// ---------------------------------------------------------------------------
// Voice table — mirrors GBA's snd_voices but each slot is just an NDS channel
// handle plus enough state to track note-off + pitch bend follow-up.
// Cap matches NDS hardware — 16 channels. Earlier 8-voice cap mirrored
// GBA's polyphony, but with envelope-driven release tails a busy piano
// over-steals into active sustains. Spending the other 8 channels we
// already have lets notes play out their full release.
// ---------------------------------------------------------------------------
#define SND_MAX_VOICES 16

typedef struct {
    int   handle;        // libnds channel id, or -1 if free
    int   smpIdx;        // sample being played (for vol_scale / pitch-bend follow-up)
    int   channel;       // MIDI channel (for pitch bend mapping)
    int   noteOffTick;   // tick (8.8 fixed) when we should stop, or 0 = let sample finish
    int   note;          // active MIDI note, for pitch bend recompute
    int   baseHz;        // freq we issued (for pitch bend recompute)
    // Envelope state (soft-fade release + decay):
    int   volHead;       // current volume (0..127) — what's on the channel now
    int   volPeak;       // initial volume issued at note-on (decay/release baseline)
    int   ageFrames;     // frames since note-on (for decay countdown)
    int   releaseFrames; // total frames in release ramp (set when releasing)
    int   releaseLeft;   // frames remaining in release; 0 = not releasing
    int   releaseStart;
#ifdef AFN_MIDI_DYNAMICS
    int   fade, fadeTarget, fadeFrames;
#endif
    int   isSfxLoop;     // 1 = looping SFX tracked for targeted stop (afn_stop_sfx_sample)
} SndVoice;

static SndVoice snd_voices[SND_MAX_VOICES];
static int snd_voice_count = SND_MAX_VOICES;

// MIDI sequencer state (these names are what setActionFunc bodies reference)
int snd_seq_active = -1;     // instanceId of currently playing song, or -1
int snd_seq_tick   = 0;      // 8.8 fixed-point ticks elapsed
int snd_seq_next   = 0;      // next note index in afn_snd_note_ptrs[snd_seq_active]
static int snd_pitch_bend[16];  // per-channel bend (-8192..+8191)

// ---------------------------------------------------------------------------
// Note → frequency. Standard equal-temperament: freq = base * 2^((note-base)/12).
// 12-entry table of 2^(n/12) in 16.16 fixed. We index by (note-base) % 12 and
// shift by octaves to handle the rest. Faster than pow() and avoids float.
// ---------------------------------------------------------------------------
// 2^(n/12) in 16.16 fixed, rounded to nearest.
static const uint32_t k_semi_2_16[12] = {
    65536,    69433,    73562,    77937,    82570,    87480,
    92682,    98193,    104031,   110217,   116771,   123716
};

static int note_to_hz(int baseHz, int noteFrom60Like, int baseNote)
{
    int rel = noteFrom60Like - baseNote;
    int oct = rel / 12;
    int sem = rel - oct * 12;
    if (sem < 0) { sem += 12; oct -= 1; }
    uint64_t hz = (uint64_t)baseHz * k_semi_2_16[sem] >> 16;
    if (oct > 0) hz <<= oct;
    else if (oct < 0) hz >>= -oct;
    if (hz < 1) hz = 1;
    if (hz > 0x7FFFFFFF) hz = 0x7FFFFFFF;
    return (int)hz;
}

// ---------------------------------------------------------------------------
// Prefer the quietest tail, never a sounding sustain or looping SFX.
static int quiet_tail(int count)
{
    int best = -1;
    for (int i = 0; i < count; ++i) {
        const SndVoice* v = &snd_voices[i];
        if (v->handle < 0 || !v->releaseLeft || v->isSfxLoop) continue;
        if (best < 0 || v->volHead < snd_voices[best].volHead) best = i;
    }
    return best;
}

static int alloc_voice(int count)
{
    // First, reclaim any slot whose hardware channel has gone silent
    // since the last audio_tick — audio_tick only runs once per frame
    // (~16ms), and a fast piano can fire several notes in a single frame.
    // Without mid-frame reclaim, slot count drifts and we steal active
    // sustains while channels are already free.
    unsigned int active = soundGetActiveChannels();
    for (int i = 0; i < count; i++) {
        if (snd_voices[i].handle >= 0 &&
            !(active & (1u << snd_voices[i].handle)))
            snd_voices[i].handle = -1;
    }
    for (int i = 0; i < count; i++) {
        if (snd_voices[i].handle < 0) return i;
    }
    int best = quiet_tail(count);
    if (best < 0) return -1;   // every voice still actively sustaining
    if (snd_voices[best].handle >= 0) soundKill(snd_voices[best].handle);
    snd_voices[best].handle = -1;
    return best;
}

// ---------------------------------------------------------------------------
// Low-level: start a sample on a voice. Used by both the MIDI sequencer
// (afn_audio_tick) and by afn_play_sfx.
// ---------------------------------------------------------------------------
static int sample_volume(int smpIdx, int velocity)
{
    int vol = (velocity * afn_pcm_vol_scale[smpIdx]) >> 8;
    return vol > 127 ? 127 : vol;
}

static void trigger(int smpIdx, int note, int vel, int durTicks, int ch, int pan, int fade)
{
    if (smpIdx < 0 || smpIdx >= AFN_SOUND_SAMPLE_COUNT) return;

    int baseHz = afn_pcm_rates[smpIdx];
    int hz = note_to_hz(baseHz, note, 60); // assume baseNote=60; multi-sample regions are baked into 'note' by exporter
#ifdef AFN_HAS_FINE_FACTOR
    // Apply per-sample fineTune as a 16.16 multiplier. The exporter emits
    // factor = round(2^(cents/1200) * 65536), keeping sub-cent precision
    // that the int sampleRate field couldn't carry. Older mapdata.h files
    // without AFN_HAS_FINE_FACTOR fall back to the rate-baked precision.
    {
        unsigned int fine = afn_pcm_fine_factor[smpIdx];
        if (fine != 65536) {
            unsigned long long h = (unsigned long long)hz * fine + 32768ULL;
            hz = (int)(h >> 16);
        }
    }
#endif

    // Volume: combine MIDI velocity (0..127) with per-sample scale (0..255).
    // libnds wants 0..127.
    int vol = sample_volume(smpIdx, vel);
    if (durTicks > 0 && vol <= 0) return;

    SoundFormat fmt = afn_pcm_is16[smpIdx] ? SoundFormat_16Bit : SoundFormat_8Bit;
    int loop = afn_pcm_loop[smpIdx];
    // NDS hardware SCHANNEL_LENGTH counts words AFTER the loop point, not
    // total. libnds soundPlaySample stuffs dataSize/4 straight into it
    // and passes loopPoint as RAW words. So:
    //   loopPoint = loop_start_samples * bytes_per_sample / 4
    //   dataSize  = (sample_count - loop_start) * bytes_per_sample   (for loop)
    //             = sample_count * bytes_per_sample                  (for one-shot)
    // The earlier "pass total size" version made the hardware play past
    // the end of the sample into the next sample's memory — exactly the
    // rogue extra notes the user heard echoing the real melody.
    int bytesPerSample = afn_pcm_is16[smpIdx] ? 2 : 1;
    int loopStart = loop ? afn_pcm_loop_start[smpIdx] : 0;
    int end = afn_pcm_lens[smpIdx];
#ifdef AFN_MIDI_DYNAMICS
    if (loop && afn_pcm_loop_end[smpIdx] > loopStart && afn_pcm_loop_end[smpIdx] < end)
        end = afn_pcm_loop_end[smpIdx];
#endif
    if (loopStart < 0 || loopStart >= end) return;
    int sampleBytes = (end - loopStart) * bytesPerSample;
    int loopWords   = (loopStart * bytesPerSample) / 4;

    // Fire-and-forget for SFX (durTicks <= 0): don't reserve a slot in
    // snd_voices[] — libnds owns the 16 hardware channels and will recycle
    // them when the (one-shot) sample ends. We only track in the voice table
    // when we need pitch-bend or note-off bookkeeping (sequenced MIDI notes).
    if (durTicks <= 0) {
        int v = loop ? alloc_voice(SND_MAX_VOICES) : -1;
        if (loop && v < 0) return;
        int h = soundPlaySample((void*)afn_pcm_ptrs[smpIdx], fmt, sampleBytes, hz,
                        vol, 64, loop ? true : false, loopWords);
        // A LOOPING SFX never ends on its own. If we left it fire-and-forget
        // its channel handle would be lost and nothing could ever stop it
        // (that's exactly the "grind loop persists after leaving the rail"
        // bug). Track it in a voice slot so afn_stop_sfx_sample can kill it.
        // noteOffTick = 0 keeps the sequencer's note-off logic from touching
        // it; isSfxLoop = 1 marks it for targeted stop. One-shot SFX stay
        // untracked — libnds recycles their channel when the sample ends.
        if (loop && h >= 0) {
            SndVoice* vc = &snd_voices[v];
            vc->handle = h; vc->smpIdx = smpIdx; vc->channel = ch;
            vc->note = note; vc->baseHz = baseHz; vc->noteOffTick = 0;
            vc->volHead = vol; vc->volPeak = vol; vc->ageFrames = 0;
            vc->releaseFrames = 0; vc->releaseLeft = 0; vc->isSfxLoop = 1;
        }
        return;
    }

    // Sequenced note — secure a tracking voice BEFORE starting the channel.
    // Critical for LOOPING (sustained-instrument) samples: a looping channel
    // never ends on its own, so if we started it without a voice nothing
    // would ever soundKill it and the note would sustain forever. That was
    // the "notes hang forever at points in the scene" bug — it triggered in
    // dense passages where all 16 voices were busy and alloc_voice failed.
    // If no voice is available, drop the note (play nothing) rather than
    // orphan a hardware channel.
    int v = alloc_voice(snd_voice_count);
    if (v < 0) return;

    int handle = soundPlaySample(
        (void*)afn_pcm_ptrs[smpIdx],
        fmt,
        sampleBytes,
        hz,
        vol,
        pan,
        loop ? true : false,
        loopWords
    );

    if (handle < 0) return;
    SndVoice* vc = &snd_voices[v];
#ifdef AFN_MIDI_DYNAMICS
    vc->fade = fade;
    vc->fadeTarget = vol;
    vc->fadeFrames = 0;
#else
    (void)fade;
#endif
    vc->handle        = handle;
    vc->smpIdx        = smpIdx;
    vc->channel       = ch;
    vc->note          = note;
    vc->baseHz        = baseHz;
    vc->noteOffTick   = (snd_seq_tick >> 8) + durTicks;
    vc->volHead       = vol;
    vc->volPeak       = vol;
    vc->ageFrames     = 0;
    vc->releaseFrames = 0;
    vc->releaseLeft   = 0;
    vc->isSfxLoop     = 0;
}

// ---------------------------------------------------------------------------
void afn_trigger_sample(int smpIdx, int note, int vel, int durTicks, int ch)
{
    trigger(smpIdx, note, vel, durTicks, ch, 64, 0);
}

// SFX entry point (called by setActionFunc-emitted PlaySfx node bodies).
// On NDS the 'fifo' arg is a no-op — channels are interchangeable.
// ---------------------------------------------------------------------------
void afn_play_sfx(int smpIdx, int gain, int fifo)
{
    (void)fifo;
    if (gain <= 0) gain = 127;
    // Ensure there's a free hardware channel for the SFX. libnds's
    // soundPlaySample silently fails when all 16 channels are busy —
    // that's how SFX go missing when MIDI BGM is dense. First reclaim
    // any tracked voice whose channel has already gone silent, then if
    // still saturated steal the oldest BGM voice already in release
    // (it would have rung out shortly anyway) so the SFX can play.
    unsigned int active = soundGetActiveChannels();
    for (int i = 0; i < SND_MAX_VOICES; i++) {
        if (snd_voices[i].handle >= 0 &&
            !(active & (1u << snd_voices[i].handle)))
            snd_voices[i].handle = -1;
    }
    if (active == 0xFFFFu) {
        int best = quiet_tail(SND_MAX_VOICES), bestAge = -1;
        if (best < 0) {
            for (int i = 0; i < SND_MAX_VOICES; i++) {
                if (snd_voices[i].handle >= 0 && !snd_voices[i].isSfxLoop && snd_voices[i].ageFrames > bestAge) {
                    best = i; bestAge = snd_voices[i].ageFrames;
                }
            }
        }
        if (best >= 0) {
            soundKill(snd_voices[best].handle);
            snd_voices[best].handle = -1;
        }
    }
    afn_trigger_sample(smpIdx, 60, gain, 0, 15);
}

// ---------------------------------------------------------------------------
// Start an instance's MIDI sequence.
// ---------------------------------------------------------------------------
void afn_play_sound(int instanceId)
{
    if (instanceId < 0 || instanceId >= AFN_SOUND_INSTANCE_COUNT) return;
    if (!afn_snd_note_ptrs[instanceId] || afn_snd_note_counts[instanceId] == 0) return;
    // Retire the previous sequence and its controller indices.
    for (int i = 0; i < SND_MAX_VOICES; ++i) {
        SndVoice* v = &snd_voices[i];
        if (v->handle >= 0 && !v->isSfxLoop) {
            soundKill(v->handle);
            v->handle = -1;
        }
    }
    snd_seq_active = instanceId;
    snd_seq_tick   = 0;
    snd_seq_next   = 0;
    for (int i = 0; i < 16; i++) snd_pitch_bend[i] = 0;
    // Editor's voiceCount was a GBA CPU-mixing budget; on NDS each voice
    // is a free hardware channel, so override to the full cap unless the
    // editor explicitly asked for less than half. That extends polyphony
    // headroom past what the editor stored and stops aggressive steals
    // from cutting active piano notes during release tails.
    int editorVoices = afn_snd_voices[instanceId];
    snd_voice_count = SND_MAX_VOICES;
    if (editorVoices > 0 && editorVoices < SND_MAX_VOICES / 2)
        snd_voice_count = editorVoices;
}

// ---------------------------------------------------------------------------
// Stop everything (called by StopSound node body).
// ---------------------------------------------------------------------------
void afn_stop_sound(void)
{
    snd_seq_active = -1;
    for (int i = 0; i < SND_MAX_VOICES; i++) {
        if (snd_voices[i].handle >= 0) soundKill(snd_voices[i].handle);
        snd_voices[i].handle = -1;
    }
}

// ---------------------------------------------------------------------------
// Stop only the voices playing a specific sample (Stop Sound node with a Sound
// Instance wired). BGM and other SFX keep playing — this is what kills a
// looping grind SFX the instant Is Not Grinding -> On Rise fires. Only looping
// SFX are tracked (afn_trigger_sample reserves a voice for them), so this hits
// them; one-shot SFX sharing the smpIdx would already have ended.
// ---------------------------------------------------------------------------
void afn_stop_sfx_sample(int smpIdx)
{
    for (int i = 0; i < SND_MAX_VOICES; i++) {
        if (snd_voices[i].handle >= 0 && snd_voices[i].isSfxLoop && snd_voices[i].smpIdx == smpIdx) {
            soundKill(snd_voices[i].handle);
            snd_voices[i].handle = -1;
        }
    }
}

// ---------------------------------------------------------------------------
// Hardware bring-up — once at boot.
// ---------------------------------------------------------------------------
void afn_audio_init(void)
{
    soundEnable();
    for (int i = 0; i < SND_MAX_VOICES; i++) snd_voices[i].handle = -1;
}

// ---------------------------------------------------------------------------
// Per-VBlank: advance the sequence, fire note-on / note-off, apply pitch bend.
// ---------------------------------------------------------------------------
void afn_audio_tick(void)
{
    // Envelope pass — advance decay while held, ramp during release, kill on
    // release end. Snap-cut only when the instance opts out of soft-fade
    // (afn_snd_soft_fade[instance] == 0) or the sample doesn't declare a
    // release tail. Tick runs at 60 Hz; convert *ms / 16 (≈*60/1000) to
    // frames cheaply.
    int nowTick = snd_seq_tick >> 8;
    int softFade = 1;
    if (snd_seq_active >= 0 && snd_seq_active < AFN_SOUND_INSTANCE_COUNT)
        softFade = afn_snd_soft_fade[snd_seq_active];
    for (int i = 0; i < SND_MAX_VOICES; i++) {
        SndVoice* vc = &snd_voices[i];
        if (vc->handle < 0) continue;
        // Drop voices whose sample played out naturally — libnds has no
        // soundActive() helper, but soundGetActiveChannels() returns a
        // bitmask of channels still running. Without this check drum hits
        // (which finish in ~50ms) keep their slot in snd_voices forever
        // and chew through the 16-voice budget.
        if (!(soundGetActiveChannels() & (1u << vc->handle))) {
            vc->handle = -1;
            continue;
        }
        if (vc->isSfxLoop) continue;
        vc->ageFrames++;
        if (!vc->releaseLeft) {
            int target = vc->volHead;
#ifdef AFN_MIDI_DYNAMICS
            while (vc->fade && afn_snd_fades[vc->fade].remaining > 0 &&
                   afn_snd_fades[vc->fade].remaining >= vc->noteOffTick-nowTick) {
                int vel = (afn_snd_fades[vc->fade++].velocity * AFN_MIDI_MASTER_VOL_FIX) >> 8;
                vc->fadeTarget = sample_volume(vc->smpIdx, vel);
                vc->fadeFrames = 6; // 100 ms
            }
            if (vc->fadeFrames > 0) {
                if (vc->fadeTarget < target)
                    target -= (target - vc->fadeTarget + vc->fadeFrames - 1) / vc->fadeFrames;
                --vc->fadeFrames;
            }
#endif
            // Stop at the authored sustain level, even on long holds.
            int span = vc->ageFrames - (afn_pcm_decay_min_ms[vc->smpIdx]*60 + 999)/1000;
            if (span > 0) {
                if (span > 60) span = 60;
                int decay = vc->volPeak * afn_pcm_decay_pct[vc->smpIdx] * span / 6000;
                if (target > vc->volPeak - decay) target = vc->volPeak - decay;
            }
            if (target < 0) target = 0;
            if (target < vc->volHead) {
                vc->volHead = target;
                soundSetVolume(vc->handle, target);
            }
        }

        // Start release once duration is up.
        if (vc->releaseLeft == 0 && vc->noteOffTick > 0 && nowTick >= vc->noteOffTick) {
            int rms = (vc->smpIdx >= 0 && vc->smpIdx < AFN_SOUND_SAMPLE_COUNT)
                      ? afn_pcm_release_ms[vc->smpIdx] : 0;
            int rframes = (rms * 60 + 999) / 1000;
            if (!softFade) rframes = 0;
            if (rframes <= 0) {
                soundKill(vc->handle);
                vc->handle = -1;
                continue;
            }
            if (vc->ageFrames <= 7 && rframes > 2) rframes = (rframes*78+50)/100;
            vc->releaseStart = vc->volHead;
            vc->releaseFrames = rframes;
            vc->releaseLeft   = rframes;
        }

        // Tick release ramp.
        if (vc->releaseLeft > 0) {
            vc->releaseLeft--;
            int fraction = vc->releaseLeft * 256 / vc->releaseFrames;
            int target = (vc->releaseStart * fraction * fraction) >> 16;
            vc->volHead = target;
            soundSetVolume(vc->handle, target);
            if (vc->releaseLeft == 0) {
                soundKill(vc->handle);
                vc->handle = -1;
            }
        }
    }

    if (snd_seq_active < 0 || snd_seq_active >= AFN_SOUND_INSTANCE_COUNT) return;

    const AfnSndNote* notes = afn_snd_note_ptrs[snd_seq_active];
    int count = afn_snd_note_counts[snd_seq_active];
    int tpf = afn_snd_tpf[snd_seq_active];
    if (!notes || count == 0) { snd_seq_active = -1; return; }

    snd_seq_tick += tpf;

    // Fire any notes whose tick has arrived.
    while (snd_seq_next < count && (notes[snd_seq_next].tick << 8) <= snd_seq_tick) {
        const AfnSndNote* n = &notes[snd_seq_next];
        if (n->smpIdx == 255) {
            // Pitch bend event: decode value from note(hi) + vel(lo)
            int bv = (n->note << 7) | n->vel;
            snd_pitch_bend[n->channel] = bv - 8192;
            // Recompute freq on any voice for that channel
            for (int i = 0; i < SND_MAX_VOICES; i++) {
                SndVoice* vc = &snd_voices[i];
                if (vc->handle < 0 || vc->isSfxLoop || vc->channel != n->channel) continue;
                // Bend ±2 semitones; map to a multiplier in 8.8 fixed
                int adj = 256 + (snd_pitch_bend[n->channel] * 256) / 49152;
                if (adj < 128) adj = 128;
                int hz = (vc->baseHz * adj) >> 8;
                hz = note_to_hz(hz, vc->note, 60);
                soundSetFreq(vc->handle, hz);
            }
        } else {
            // Scale BGM velocity by the editor's master dB so the user can
            // pull MIDI down (or up) at export time without touching SFX.
            // Fallback for older mapdata.h files without the macro is unity.
#ifdef AFN_MIDI_MASTER_VOL_FIX
            int bgmVel = (n->vel * AFN_MIDI_MASTER_VOL_FIX) >> 8;
            if (bgmVel > 127) bgmVel = 127;
#else
            int bgmVel = n->vel;
#endif
            if (bgmVel > 0 && n->dur > 0) {
#ifdef AFN_MIDI_DYNAMICS
                trigger(n->smpIdx, n->note, bgmVel, n->dur, n->channel, n->pan, n->fade);
#else
                afn_trigger_sample(n->smpIdx, n->note, bgmVel, n->dur, n->channel);
#endif
            }
        }
        snd_seq_next++;
    }

    // Loop handling — same semantics as GBA's afn_sound_tick.
    if (afn_snd_loop[snd_seq_active]) {
        int loopEnd = afn_snd_loop_end[snd_seq_active];
        if (loopEnd > 0 && nowTick >= loopEnd) {
            int loopStart = afn_snd_loop_start[snd_seq_active];
            snd_seq_tick = loopStart << 8;
            snd_seq_next = 0;
            while (snd_seq_next < count && notes[snd_seq_next].tick < loopStart)
                snd_seq_next++;
            for (int i = 0; i < 16; i++) snd_pitch_bend[i] = 0;
            // Voices that were sustaining when the loop wrapped have a
            // noteOffTick relative to the pre-wrap tick — that's now way
            // in the future, so they'd never release on their own. Force
            // each one into its release ramp so old notes ring out
            // properly instead of sustaining forever across the seam.
            for (int i = 0; i < SND_MAX_VOICES; i++) {
                SndVoice* vc = &snd_voices[i];
                if (vc->handle < 0 || vc->isSfxLoop || vc->releaseLeft > 0) continue;
                int relFrames = 0;
                if (vc->smpIdx >= 0 && vc->smpIdx < AFN_SOUND_SAMPLE_COUNT)
                    relFrames = (afn_pcm_release_ms[vc->smpIdx] * 60 + 999) / 1000;
                if (!softFade || relFrames < 1) relFrames = 1;
                vc->releaseStart = vc->volHead;
                vc->releaseFrames = relFrames;
                vc->releaseLeft   = relFrames;
                vc->noteOffTick   = snd_seq_tick >> 8;
            }
        }
    } else if (snd_seq_next >= count) {
        // Wait for tails to finish before clearing the active slot — once all
        // hardware channels report idle, mark sequence done.
        int anyActive = 0;
        for (int i = 0; i < SND_MAX_VOICES; i++) {
            if (snd_voices[i].handle >= 0 && !snd_voices[i].isSfxLoop) { anyActive = 1; break; }
        }
        if (!anyActive) snd_seq_active = -1;
    }
}

#endif // AFN_HAS_SOUND
