#ifndef STEAM_AUDIO_REVERB_EQ_H
#define STEAM_AUDIO_REVERB_EQ_H

#include "phonon.h"
#include <vector>

// The filter simulated reverb needs to sound like its room, for the dry sound that is fed to it.
// Played as it comes, reverb is some 10 dB too loud below 800 Hz and as much too quiet above 2 kHz:
// - Decoding first-order ambisonics for headphones takes 5 to 15 dB off everything above 1 kHz.
// - Steam Audio builds impulse responses from noise in three bands whose sum dips between them.
// - Its noise carries 11 dB more energy than the simulated energy it stands for.
std::vector<float> make_reverb_eq(IPLContext ctx, IPLAudioSettings audio_cfg, IPLHRTF hrtf, IPLAmbisonicsDecodeEffect decoder, int order);

#endif // STEAM_AUDIO_REVERB_EQ_H
