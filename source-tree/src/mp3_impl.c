// minimp3 + minimp3_ex's implementation, in a translation unit of its own so the title's code builds with -Werror
// while the decoder keeps upstream's warnings-free-but-relaxed build. Included by src/player.c for declarations.
#define MINIMP3_IMPLEMENTATION
#include "minimp3_ex.h"
