// SPDX-License-Identifier: GPL-2.0-or-later
// Included inside SpiderWait. These leaves follow the guest SysV ABI. A caller
// with an interior resume address always goes through the original dispatcher.
constexpr Signature leaves[]{ArenaAlloc, ArenaRoom, ObjectView};
std::atomic<unsigned> leaf_mask{};
UnitFn original_leaf[3]{};

template<class T> inline T ArenaRead(uintptr_t ptr) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(ptr), sizeof(v));
    return v;
}
inline void ArenaWrite(uintptr_t ptr, uint32_t v) {
    std::memcpy(reinterpret_cast<void*>(ptr), &v, sizeof(v));
}

template<unsigned I> bool RenderLeaf(GuestState* s) {
    if (s->_pad1 || !(leaf_mask.load(std::memory_order_acquire) & (1u << I))) return false;
    const auto ptr = s->gregs[RDI];
    const auto sp = s->gregs[RSP];
    const auto ret = ArenaRead<uint64_t>(sp);
    uint64_t result;
    if constexpr (I == 2) {
        result = ArenaRead<uint64_t>(ptr + 16);
    } else {
        const uint64_t minimum = ArenaRead<uint32_t>(ptr + 32);
        const uint64_t requested = s->gregs[I == 0 ? RDX : RSI];
        const auto align = int64_t(minimum) < int64_t(requested) ? requested : minimum;
        const auto offset = (ArenaRead<uint32_t>(ptr + 28) + align - 1) & (0ull - align);
        const auto committed = ArenaRead<uint32_t>(ptr + 24);
        if constexpr (I == 1) {
            const uint64_t left = committed - offset;
            result = int64_t(left) < 0 ? 0 : left;
        } else {
            // The fallback does its own alignment, commit, allocation log and
            // failure handling. Do not write a partial result before handing off.
            const auto end = offset + s->gregs[RSI];
            if (end > ArenaRead<uint32_t>(ptr + 16) ||
                ((ArenaRead<uint32_t>(ptr + 36) & 1) && end > committed) ||
                ArenaRead<uint32_t>(ptr + 52) != 0 ||
                ArenaRead<uint64_t>(ptr + 40) != 0) return false;
            const auto peak = ArenaRead<uint32_t>(ptr + 56);
            const auto count = ArenaRead<uint32_t>(ptr + 48);
            result = ArenaRead<uint64_t>(ptr + 8) + offset;
            ArenaWrite(ptr + 28, uint32_t(end));
            ArenaWrite(ptr + 56, std::max(peak, uint32_t(end)));
            ArenaWrite(ptr + 48, count + 1);
        }
    }
    s->gregs[RAX] = result;
    s->gregs[RSP] = sp + 8;
    s->rip = ret;
    return true;
}
template<unsigned I> void DispatchLeaf(GuestState* s) {
    if (!RenderLeaf<I>(s)) original_leaf[I](s);
}
inline bool LeafAt(GuestState* s, uint64_t addr) {
    switch (addr) {
    case ArenaAlloc.offset: return RenderLeaf<0>(s);
    case ArenaRoom.offset: return RenderLeaf<1>(s);
    case ObjectView.offset: return RenderLeaf<2>(s);
    default: return false;
    }
}
void InstallRenderLeaves(const Signature (&sites)[3] = leaves) {
    static_assert(ArenaAlloc.size <= 0x180);
    if (!Enabled("BB_SPIDER_RENDER_LEAVES") || !E.dirty_flags || !E.ehashes) return;
    const UnitFn entries[]{DispatchLeaf<0>, DispatchLeaf<1>, DispatchLeaf<2>};
    for (unsigned i = 0; i < std::size(leaves); ++i) {
        const auto sig = sites[i];
        if (!Matches(sig)) continue;
        const auto idx = ExactOriginalUnit(sig.offset, sig.offset + sig.size);
        if (!idx || !E.units[*idx].fn || CurrentUnitFn(*idx) != E.units[*idx].fn) continue;
        original_leaf[i] = E.units[*idx].fn;
        // Allocation may need the full guest unit. Redirect its direct calls
        // only when the complete, independently checked slow path is present.
        if (i == 0 && arena_fallback.part.units &&
            arena_fallback.part.function.end == sig.offset + sig.size) {
            arena_fallback.part.replaces_dirty = true;
            parts.push_back(arena_fallback.part);
        }
        leaf_mask.fetch_or(1u << i, std::memory_order_release);
        if (i || arena_fallback.part.replaces_dirty) DirtyOne(*idx);
        SetUnitFn(*idx, entries[i]);
    }
    std::printf("Spider-Man AOT render leaves mask=%u arena fallback=%d\n",
                leaf_mask.load(), arena_fallback.part.replaces_dirty);
}

// Stay in the verified render loop for a bounded batch of ready jobs. The
// original unit still owns the mutex, job selection, callback and unlock.
// Reuse the just-popped pause stack slot. Never replay a non-local return.
UnitFn render_poll{};
constexpr uint32_t PollReturn = RenderReturn - 5;
void InstallPollBatch() {
    if (!Enabled("BB_SPIDER_JOB_BATCH") || E.stats || E.trace || !Matches(RenderLoop) ||
        !Matches(PollRenderJobs)) return;
    const auto* last = E.units + E.count;
    const auto* p = std::lower_bound(E.units, last, PollRenderJobs.offset,
        [](const UnitEntry& u, uint32_t v) {return u.vaddr < v;});
    if (p != last && p->vaddr == PollRenderJobs.offset && !E.dirty[p-E.units] &&
        !E.extra[p-E.units] && CurrentUnitFn(p-E.units)==p->fn) render_poll=p->fn;
}
inline void BatchReadyJobs(GuestState* s, uint64_t sp, uint64_t ret) {
    if (!render_poll || s->_pad1 || job_error || !short_render_retry) return;
    const auto return_pc = E.base + PollReturn;
    for (unsigned i=0; i<32; ++i) {
        if (!(roles.load(std::memory_order_acquire)&Render) ||
            s->gregs[R13]!=E.base+RenderState || Load<uint32_t>(RenderState)!=1 ||
            !RenderJobsPending()) break;
        s->gregs[RAX]=1;
        s->gregs[RDI]=0;
        s->gregs[RSI]=s->gregs[RBX];
        s->gregs[RDX]=s->gregs[R15];
        s->gregs[RSP]=sp;
        std::memcpy(reinterpret_cast<void*>(sp),&return_pc,8);
        s->rip=E.base+PollRenderJobs.offset;
        render_poll(s);
        if (s->rip != return_pc || s->gregs[RSP] != sp+8 || s->_pad1) return;
        std::memcpy(reinterpret_cast<void*>(sp), &ret, 8);
        s->rip=ret;
        if (job_error) break;
    }
}
