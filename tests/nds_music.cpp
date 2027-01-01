// Standalone exporter regression and optional mapdata.h fixture for ARM9.
#include "../src/platform/nds/nds_package.cpp"
#include <cassert>
using namespace Affinity;

int main(int argc, char** argv) {
    GBASoundSampleExport strings;
    strings.gmProgram = 49;
    strings.sampleRate = 16000;
    strings.loopStart = 8000;
    strings.loopEnd = 8800;
    for (int i=0; i<9000; ++i) {
        double value = std::sin(6.28318530718*440*i/16000)*std::min(1., i/7400.);
        strings.data16.push_back(int16_t(20000*value));
        strings.data.push_back(int8_t(80*value));
    }
    auto fx = strings;
    fx.data16.clear();
    fx.loopStart = 0;
    fx.loopEnd = 800;
    for (int i=0; i<800; ++i) fx.data[i] = int8_t(30*std::sin(6.28318530718*220*i/16000));
    GBASoundInstanceExport song, sfx;
    song.ticksPerBeat = 60;
    song.tempo = 60;
    song.loop = true;
    song.loopEndTick = 240;
    song.notes = {{0,0,60,96,165,0}, {180,0,64,120,30,0}, {180,0,67,120,30,0},
                  {180,0,72,120,30,0}, {181,0,64,0,0,255}};
    song.controllers = {{0,0,10,32},{0,0,91,48},{90,0,11,90},{120,0,11,127}};
    sfx.isSfx = true;
    sfx.sfxSampleIdx = 1;
    std::vector<GBASoundSampleExport> samples{strings,fx};
    std::vector<GBASoundInstanceExport> songs{song,sfx};
    auto mix = NdsMusic::prepare(samples,songs);
    assert(mix.notes[0][0].pan==32 && mix.notes[0][0].fade==1);
    assert(mix.fades.size()==3 && mix.fades[1].velocity==48 && mix.fades[1].remaining==75);
    assert(songs[0].notes[0].velocity==96 && songs[0].notes[1].velocity<120);
    assert(songs[0].notes[4].velocity==0 && songs[0].notes[4].sampleIdx==255);
    assert(samples[1].data==fx.data && samples[1].loopStart==0);
    auto& s = samples[0];
    assert(s.loopStart%2==0 && s.loopEnd-s.loopStart==800 && s.data16[0]==0);
    assert(s.data.size()==s.data16.size() && int(s.data.size())==s.loopEnd);
    assert(std::abs(s.data16[s.loopStart]-s.data16[s.loopStart-800])<4);
    if (argc>1) {
        bool ok = GenerateNDSMapData(argv[1], {}, {}, {}, {}, 0, {strings,fx}, {song,sfx},
                                     {}, false, {}, {}, {}, {}, {}, 0, 0, {});
        assert(ok);
    }
    std::puts("NDS MIDI export OK");
}
