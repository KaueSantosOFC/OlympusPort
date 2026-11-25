// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <boost/container/set.hpp>
#include <boost/container/small_vector.hpp>
#include "common/types.h"

namespace Serialization {
struct Archive;
}

namespace Shader {

#if 0 // tools/aot: the console's path on the host too
using PFN_SrtWalker = void PS4_SYSV_ABI (*)(const u32* /*user_data*/, u32* /*flat_dst*/);
#else
// gow3: without a JIT the walker is a bytecode program (switch/gpulib/shim/xbyak) run by an
// interpreter; the handle keeps the call syntax of the x86 function pointer.
void SrtWalkerRun(const u8* code, const u32* user_data, u32* flat_dst);
struct SrtWalkerHandle {
    const u8* code{};
    void operator()(const u32* user_data, u32* flat_dst) const {
        SrtWalkerRun(code, user_data, flat_dst);
    }
    explicit operator bool() const {
        return code != nullptr;
    }
};
using PFN_SrtWalker = SrtWalkerHandle;
#endif
PFN_SrtWalker RegisterWalkerCode(const u8* ptr, size_t size);

struct PersistentSrtInfo {
    // Special case when fetch shader uses step rates.
    struct SrtSharpReservation {
        u32 sgpr_base;
        u32 dword_offset;
        u32 num_dwords;
    };

    PFN_SrtWalker walker_func{};
    size_t walker_func_size{};
    u32 flattened_bufsize_dw = 16; // NumUserDataRegs

    void Serialize(Serialization::Archive& ar) const;
    bool Deserialize(Serialization::Archive& ar);
};

} // namespace Shader
