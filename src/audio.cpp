// Audio output. FMOD inside libunity dlopen()s libOpenSLES.so/libaaudio.so and looks
// up their entry points; until those are bridged to SDL audio, the lookups fail and
// FMOD runs without an output device.
#include "bionic.h"

namespace abr {

void register_audio() {}

}  // namespace abr
