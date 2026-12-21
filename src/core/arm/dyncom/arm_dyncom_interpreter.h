// Copyright 2014 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

struct ARMul_State;

unsigned InterpreterMainLoop(ARMul_State* state);

namespace Core {
class Timing;
}

/// The timer SVC 0x28 (svctick / jitsvc) charges and reads: by default the running core's; the
/// JIT tests point it at their own (they run the interpreter without cores). Takes the CPU and
/// returns a Core::Timing::Timer* (void* here: a nested class cannot be declared ahead)
extern void* (*g_svc_timer_hook)(ARMul_State* cpu);
