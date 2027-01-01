// Link with nds_runtime/source/audio.c and the test export from nds_music.cpp.
#include "affinity.h"
int main(void)
{
    powerOn(POWER_ALL);
    videoSetMode(MODE_0_2D);
    BG_PALETTE[0] = RGB15(2, 16, 17);
    afn_audio_init();
    afn_play_sound(0);
    for (int frame = 0;; ++frame) {
        swiWaitForVBlank();
        if (frame == 160) afn_play_sfx(1, 70, 0);
        if (frame == 270) afn_stop_sfx_sample(1);
        afn_audio_tick();
    }
}
