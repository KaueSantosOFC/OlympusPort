// Pre-loading tool's host build (tools/aot): the translator takes the console's (AArch64) paths on x86-64 too, so the SRT
// walker is the same bytecode and the GLSL comes out as on the Switch (gpu/shadps4/common/arch.h stays untouched: its
// hash is part of the translation cache's version).
#pragma once
#define ARCH_ARM64 1
