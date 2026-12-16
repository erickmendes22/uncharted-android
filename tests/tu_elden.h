// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

// Compare only hardware-visible fields, including null and partial binds.
template<class Binding>
static inline bool er_set_vb(Binding& binding, uint64_t base, uint32_t size)
{
   if (binding.base == base && binding.size == size)
      return false;
   binding.base = base;
   binding.size = size;
   return true;
}
static inline bool er_single_ssbo(bool s16, bool isam, bool s8)
{
   return s16 && isam && !s8;
}

static inline bool er_batch_sets(unsigned gen, bool full, bool samples, bool topology,
                                 bool lines, bool tess)
{
   return (gen == 7 || gen == 8) && !full && !samples && !topology && !lines && !tess;
}

// A short resumed MRT pass would have to load and store the full tile set.
// Leave full clears, single targets and sustained overdraw to the profiler.
static inline bool er_resume_sysmem(unsigned gen, unsigned w, unsigned h, unsigned layers,
                                    unsigned draws, unsigned preserved)
{
   return gen == 8 && w == 1280 && h == 720 && layers == 1 &&
          draws >= 5 && draws <= 16 && preserved >= 3;
}

// Do not pay the binning and tile reload cost on short stored subrects.
static inline unsigned er_direct_class(unsigned gen, unsigned w, unsigned h, unsigned layers,
                                      unsigned draws, unsigned kept, unsigned attachments,
                                      unsigned rw, unsigned rh) {
   if (er_resume_sysmem(gen,w,h,layers,draws,kept)) return 1;
   if (gen!=8 || layers!=1 || draws<5 || !rw || !rh || rw>w || rh>h) return 0;
   if (w==1280 && h==720 && kept>=3 && draws<=24) return 2;
   if (w==1280 && h==720 && kept==2 && attachments<=3 && draws<=8) return 3;
   if (w==4096 && h==4096 && kept==1 && attachments==1 && draws<=16 &&
       uint64_t(rw)*rh<=2097152) return 4;
   return 0;
}
