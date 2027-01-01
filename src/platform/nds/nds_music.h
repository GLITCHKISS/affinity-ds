#pragma once
#include "../gba/gba_package.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace Affinity::NdsMusic {

// The DS shares each region across pitches. Keep its pitch and loop length,
// and do the expensive envelope and room work once, during export.
struct Patch { int attack, release; };
inline Patch patch(int gm) {
    switch (gm) {
    case 0:  return {6,285};
    case 9:  return {9,330};
    case 24: return {5,230};
    case 32: return {4,108};
    case 45: return {5,160};
    case 46: return {7,310};
    case 48: return {42,230};
    case 49: return {42,250};
    case 60: return {11,190};
    case 71: return {10,148};
    case 73: return {14,155};
    default: return {5,250};
    }
}

template<class T>
inline void shape(std::vector<T>& data, GBASoundSampleExport& sample, double send) {
    const int hz = sample.sampleRate;
    const int end = sample.loop && sample.loopEnd > 0 ? sample.loopEnd : (int)data.size();
    const int loop = sample.loop ? sample.loopStart : end;
    if (hz <= 0 || end <= 0 || end > (int)data.size() || loop < 0 || loop > end ||
        (sample.loop && loop == end)) return;
    const int gm = sample.gmProgram;
    const bool strings = gm == 48 || gm == 49;
    const int attack = std::max(1, hz * patch(gm).attack / 1000);
    const int word = 4 / sizeof(T);
    const int period = end - loop;
    // Start the hardware loop only after the attack and reflections settle.
    // Repeat whole periods to get a word-sized loop without detuning it.
    int start = loop, length = period;
    if (sample.loop) {
        int reflection = send > 0 ? hz * 92 / 1000 : 0;
        start = std::max({loop + reflection, attack, strings ? hz / 10 : 0});
        start = (start + word - 1) / word * word;
        while (length % word != 0) length += period;
        // A misaligned long loop can multiply ROM and main RAM usage.
        // Preserve the original region rather than expanding it unboundedly.
        if (length - period > hz / 2) return;
    }
    const int size = start + length;
    std::vector<double> dry(size), out(size);
    for (int i = 0; i < size; ++i)
        dry[i] = data[i < end ? i : loop + (i-loop)%period];

    if (strings) {
        // Level the bow with a moving RMS. Use a single gain for the
        // repeating portion so a short loop cannot acquire a pulsing seam.
        const int radius = std::max(1, hz * 25 / 1000);
        std::vector<double> sum(size+1);
        for (int i = 0; i < size; ++i) sum[i+1] = sum[i] + dry[i]*dry[i];
        auto rms = [&](int a, int b) {
            return std::sqrt((sum[b]-sum[a]) / (b-a));
        };
        int ref = sample.loop ? start : size/2;
        double target = .86 * rms(ref, size);
        if (target > 0) {
            for (int i = 0; i < size; ++i) {
                double local = rms(std::max(0,i-radius), std::min(size,i+radius));
                double gain = std::min(3., target/std::max(1.,local));
                if (sample.loop) {
                    double blend = std::clamp(double(start-i)/radius, 0., 1.);
                    gain = .86 + (gain-.86)*blend;
                }
                dry[i] *= gain;
            }
        }
    }
    // Keep a dry copy to prevent feedback. The loop reads the same phase
    // on every pass, even when the delay is longer than one period.
    constexpr int ms[] = {19,32,46,68,92};
    constexpr double level[] = {.12,.09,.15,.06,.035};
    double peak = 1;
    for (int i = 0; i < size; ++i) {
        double y = dry[i];
        if (send > 0) {
            for (int j = 0; j < 5; ++j) {
                int k = i - hz*ms[j]/1000;
                if (k >= 0) y += dry[k] * level[j] * send;
            }
        }
        if (i < attack) y *= .5 - .5*std::cos(3.141592653589793*i/attack);
        out[i] = y;
        peak = std::max(peak, std::abs(y));
    }
    const double ceiling = sizeof(T)==2 ? 32767. : 127.;
    const double gain = std::min(1., ceiling/peak);
    data.resize(size);
    for (int i=0; i<size; ++i) data[i] = T(std::lround(out[i]*gain));
    if (sample.loop) {
        sample.loopStart = start;
        sample.loopEnd = size;
    }
}

struct Fade { int remaining, velocity; };
struct NoteMix { int pan = 64, fade = 0; };
struct Mix {
    std::vector<std::vector<NoteMix>> notes;
    std::vector<Fade> fades{{0,0}};
};

struct Controller {
    int tick = 0, volume = 100, expression = 127, pan = 64, room = 32;
    double gain() const {
        double x = (volume/100.) * (expression/127.);
        return x*x;
    }
};

inline Mix prepare(std::vector<GBASoundSampleExport>& samples,
                   std::vector<GBASoundInstanceExport>& songs) {
    Mix mix;
    std::vector<double> sends(samples.size());
    std::vector<int> uses(samples.size());
    std::vector<bool> sfx(samples.size());
    for (auto& song : songs) {
        mix.notes.emplace_back(song.notes.size());
        if (song.isSfx) {
            if (unsigned(song.sfxSampleIdx) < samples.size()) sfx[song.sfxSampleIdx] = true;
            continue;
        }
        std::array<std::vector<Controller>,16> lanes;
        for (auto& lane : lanes) lane.emplace_back();
        std::stable_sort(song.controllers.begin(), song.controllers.end(),
                         [](auto& a, auto& b){return a.tick < b.tick;});
        for (auto& cc : song.controllers) {
            if (unsigned(cc.channel)>=16 || cc.tick<0) continue;
            auto& lane = lanes[cc.channel];
            if (lane.back().tick != cc.tick) lane.push_back(lane.back());
            auto& state = lane.back();
            state.tick = cc.tick;
            switch (cc.cc) {
            case 7: state.volume = cc.value; break;
            case 10: state.pan = cc.value; break;
            case 11: state.expression = cc.value; break;
            case 91: state.room = cc.value; break;
            }
        }
        // Group near-simultaneous attacks, including slightly offset doubles.
        const double ticks = std::max(1., song.tempo*song.ticksPerBeat/60.);
        const int window = int(.022*ticks);
        std::vector<double> power(song.notes.size()+1);
        std::vector<double> gains(song.notes.size());
        std::vector<size_t> offsets(song.notes.size());
        for (size_t i=0; i<song.notes.size(); ++i) {
            auto& n = song.notes[i];
            power[i+1] = power[i];
            if (n.sampleIdx==255 || unsigned(n.sampleIdx)>=samples.size() || unsigned(n.channel)>=16) continue;
            auto& lane = lanes[n.channel];
            auto it = std::upper_bound(lane.begin(), lane.end(), n.tick,
                                       [](int tick,const Controller& c){return tick<c.tick;});
            if (it==lane.begin()) continue;
            offsets[i] = it-lane.begin();
            const auto& state = *(it-1);
            mix.notes.back()[i].pan = state.pan;
            sends[n.sampleIdx] += state.room/127.;
            ++uses[n.sampleIdx];
            gains[i] = state.gain();
            double amplitude = n.velocity * gains[i] * samples[n.sampleIdx].volScale / 256.;
            power[i+1] += amplitude*amplitude;
        }
        size_t a = 0, b = 0;
        for (size_t i=0; i<song.notes.size(); ++i) {
            auto& n = song.notes[i];
            if (!offsets[i]) continue; // Includes pitch bend events.
            while (a<i && song.notes[a].tick<n.tick-window) ++a;
            while (b<song.notes.size() && song.notes[b].tick<=n.tick+window) ++b;
            double chord = std::sqrt(power[b]-power[a]);
            double solo = std::sqrt(power[i+1]-power[i]);
            double trim = std::max(.562, std::pow(std::max(1.,solo/96.),-.55)
                                      * std::pow(std::max(1.,chord/185.),-.80));
            double base = n.velocity*trim;
            auto velocity = [&](double gain) {return std::clamp(int(std::lround(base*gain)),0,127);};
            int v = n.velocity = velocity(gains[i]);
            auto& lane = lanes[n.channel];
            auto& info = mix.notes.back()[i];
            for (size_t j=offsets[i]; j<lane.size() && lane[j].tick<n.tick+n.duration; ++j) {
                int next = velocity(lane[j].gain());
                if (next >= v) continue; // Held voices can fade but never ramp back up.
                if (!info.fade) info.fade = (int)mix.fades.size();
                mix.fades.push_back({n.tick+n.duration-lane[j].tick,next});
                v = next;
            }
            if (info.fade) mix.fades.push_back({0,0});
        }
    }
    for (size_t i=0; i<samples.size(); ++i) {
        auto& s = samples[i];
        if (sfx[i] || !uses[i] || s.gmProgram<0) continue;
        if (s.releaseMs == 250) s.releaseMs = patch(s.gmProgram).release;
        if (!s.data16.empty() && s.data16.size()==s.data.size()) {
            shape(s.data16, s, sends[i]/uses[i]);
            s.data.resize(s.data16.size()); // data.size() drives both export formats
        } else {
            shape(s.data, s, sends[i]/uses[i]);
        }
    }
    return mix;
}
} // namespace Affinity::NdsMusic
