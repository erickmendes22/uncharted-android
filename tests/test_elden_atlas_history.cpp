#include "video_core/renderer_vulkan/elden_gpu_trail.h"
#include <cassert>
using namespace Vulkan::Trail;

int main() {
    AtlasCounts atlas{};
    assert(!atlas.last);
    atlas.Add(10, 20, 20, 21);
    atlas.Add(11, 21, 20, 21);
    atlas.Add(12, 22, 20, 21);
    assert(atlas.confirmed == 1 && atlas.pending == 1 && atlas.recorded == 1);
    assert(atlas.last == 12);
    AtlasCounts before_submit{};
    before_submit.Add(31, 101, 100, 100);
    assert(!before_submit.confirmed && !before_submit.pending && before_submit.recorded == 1);
    Note({"atlas-direct", 1, 2, 0, 20, 3, 1, 0});
    Note({"atlas-indexed", 1, 2, 0, 21, 3, 1, 0});
    Note({"atlas-indirect", 1, 2, 0, 22, 3, 1, 0});
    Note({"draw", 1, 2, 0, 22, 3, 1, 0});
    accepted.store(21);
    Report(20);
}
