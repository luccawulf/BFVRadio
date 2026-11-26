/* miniaudio's implementation, in a translation unit of its own.
 *
 * Kept as C rather than C++ because that is the configuration its author
 * supports first, and compiled with warnings turned down: it is vendored
 * third-party code and its warnings are not ours to fix.
 *
 * MA_NO_ENCODING drops the WAV writer, which a radio has no use for. Decoding
 * stays on: miniaudio bundles dr_wav, dr_flac and dr_mp3, so .wav, .flac and
 * .mp3 all work out of the box. Ogg Vorbis would need stb_vorbis bolted on
 * separately and is deliberately not supported.
 */

#define MA_IMPLEMENTATION
#define MA_NO_ENCODING

#include "miniaudio.h"
