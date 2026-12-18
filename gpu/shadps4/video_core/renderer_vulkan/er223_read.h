// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
namespace Elden223 {
// Never reuse a borrowed pointer past a potentially mutating transition.
struct ReadPrefix {
    unsigned end;
    bool whole;
    ReadPrefix(bool enabled, unsigned count) : end(enabled ? count : 0), whole(enabled) {}
    void Stop(unsigned i, bool mixed) {
        whole=false;
        end=mixed ? i : 0;
    }
};
// Same no-op as Runtime::Transit. Used only by serial, native Elden
// texture sets. Proxies must still reach SceneTargets::NativeAccess.
template<class Image, class Layout, class Stage, class Access>
inline bool SameNativeRead(const Image& im, Layout layout, Stage stage, Access access) {
    if (im.scene_proxy || im.usage.storage || im.usage.render_target ||
        im.info.props.is_depth || !im.backing->subresource_states.empty()) return false;
    const auto& s = im.backing->state;
    return s.layout == layout && s.access_mask == access && s.pl_stage == stage;
}
}
