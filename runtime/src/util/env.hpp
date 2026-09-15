#pragma once
#include <cstdlib>

// ─── Cached getenv ───────────────────────────────────────────────────────────
//
// std::getenv() is a linear scan of `environ` with a strncmp per entry — it is
// not a hash lookup. VM::invoke used to call it three times per Java method
// call (J2ME_TRACE_INVOKE / _ARGS / _RET) and the interpreter once per
// PUTFIELD/PUTSTATIC (J2ME_TRACE_FIELD). With tracing *off* that was ~47% of
// interpreter CPU: a headless bejeweled_240x320 run at --ticks 4000 went from
// 2.00s to 1.05s of user time once these were cached.
//
// Nothing in the runtime calls setenv() after startup, so each name only has
// to be read once. What remains per call is a guard-byte load and a branch.
//
//   if (const char* v = J2ME_ENV("J2ME_TRACE_INVOKE")) { ... }
//
// Only use this for knobs read from the environment at startup. Anything that
// can legitimately change mid-run needs a real std::getenv.
#define J2ME_ENV(name)                                            \
    ([]() -> const char* {                                        \
        static const char* const j2me_env_cached = std::getenv(name); \
        return j2me_env_cached;                                   \
    }())
