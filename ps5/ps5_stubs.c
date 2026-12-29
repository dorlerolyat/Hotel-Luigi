/* PS5 stubs for movie::MediaData and movie::Buffer (FFmpeg decoder not linked on console;
 * nnmovie.c fails Extractor/Decoder gracefully so pre-rendered movies skip cleanly instead of crashing). */
#ifdef __PS5__
#include "hostrt.h"

static void movie_noop(Ctx *c) { (void)c; }
static void movie_ret0(Ctx *c) { c->x[0] = 0; }

static const ImportDef ps5_movie_extra[] = {
    {"_ZN5movie6BufferC1Ev", movie_noop},
    {"_ZN5movie6BufferC1EPvm", movie_noop},
    {"_ZN5movie6BufferD1Ev", movie_noop},
    {"_ZN5movie6Buffer8SetRangeEii", movie_noop},
    {"_ZNK5movie6Buffer4SizeEv", movie_ret0},
    {"_ZNK5movie6Buffer6OffsetEv", movie_ret0},
    {"_ZN5movie9MediaDataC1Ev", movie_noop},
    {"_ZN5movie9MediaDataD1Ev", movie_noop},
    {"_ZN5movie9MediaData5ClearEv", movie_noop},
    {"_ZNK5movie9MediaData10FindStringEPKcPS2_", movie_ret0},
    {"_ZNK5movie9MediaData9FindInt32EPKcPi", movie_ret0},
    {"_ZNK5movie9MediaData9FindInt64EPKcPl", movie_ret0},
};

void register_movie_mf_imports(void) {
    register_imports(ps5_movie_extra, (int)(sizeof ps5_movie_extra / sizeof ps5_movie_extra[0]));
}
#endif
