// The "Recompiled" CPU core: instead of JITing or interpreting a game's MIPS code, PPSSPP runs the
// game's statically recompiled version, which lives in a plugin (RecompPluginAbi.h).
//
// It is a JitInterface like the IR and native JITs, so everything around it is unchanged: the Core
// loop, CoreTiming, the kernel, GE, frame presentation and the UI all stay PPSSPP's.
#pragma once

#include "Core/MIPS/JitCommon/JitCommon.h"

namespace MIPSComp {

// Returns null when the game has no plugin (the caller falls back to another core).
JitInterface *CreateRecompJit(MIPSState *mipsState);

}  // namespace MIPSComp
