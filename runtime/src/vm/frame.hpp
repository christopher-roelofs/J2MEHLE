#pragma once
#include "value.hpp"
#include "class_def.hpp"
#include <cstdint>
#include <stdexcept>
#include <string>

// Cold-path helpers — throwing std::runtime_error keeps them out of the
// header so push()/pop() bodies stay small enough for the compiler to
// inline across translation units. Defined in frame.cpp (or inline in
// this header if declared static below).
namespace frame_detail {
[[noreturn]] inline void overflow(uint32_t sp) {
    throw std::runtime_error("operand stack overflow (sp=" + std::to_string(sp) + ")");
}
[[noreturn]] inline void underflow_pop() {
    throw std::runtime_error("operand stack underflow (pop)");
}
[[noreturn]] inline void underflow_peek(uint32_t depth, uint32_t sp) {
    throw std::runtime_error("operand stack underflow (peek depth=" +
                             std::to_string(depth) + " sp=" + std::to_string(sp) + ")");
}
}  // namespace frame_detail

// ─── Frame ───────────────────────────────────────────────────────────────────
// One activation record: a method call in progress.
//
// Locals and operand stack are NOT owned by the Frame. Both point into the
// running thread's slot arena (JavaThread::slot_arena), carved out by
// VM::invoke_into's SlotScope and released when that scope exits. Frames are
// strictly LIFO, so the arena is just a bump pointer.
//
// These used to be two std::vectors sized from the Code attribute's
// max_locals / max_stack, which cost two malloc/free pairs on *every* Java
// method call — the single largest allocation source in the interpreter.
// Carving them out of a per-thread arena makes a call a pointer bump plus a
// memset of the frame's own slots.
//
// Consequences worth knowing:
//   - Frame is trivially copyable. Moving one into/out of the frame deque
//     copies ~40 bytes and owns nothing, so there is no destructor ordering
//     to worry about on the exception path.
//   - A Frame is only valid while its SlotScope is alive. Read a completed
//     frame's return value before that scope exits (VM::invoke_into does).
//   - The arena is per-thread, and only one green thread runs at a time, so
//     no synchronisation is needed.

struct Frame {
    MethodDef*  method  = nullptr;
    ClassDef*   klass   = nullptr;   // class that owns the method
    uint32_t    pc      = 0;

    Slot*    locals  = nullptr;   // nlocals slots, arena-owned
    Slot*    stack   = nullptr;   // nstack slots, immediately after locals
    uint32_t nlocals = 0;         // = max_locals
    uint32_t nstack  = 0;         // = max_stack (operand stack capacity)
    uint32_t sp      = 0;         // operand stack depth

    Frame() = default;

    // `slots` must point at (n_locals + n_stack) zeroed slots in the
    // owning thread's arena. Zeroed matters: the GC scans every local
    // conservatively, so a leftover slot from a previous frame could
    // resurrect a stale ObjRef.
    Frame(MethodDef* m, ClassDef* k, Slot* slots,
          uint32_t n_locals, uint32_t n_stack)
        : method(m), klass(k),
          locals(slots), stack(slots + n_locals),
          nlocals(n_locals), nstack(n_stack) {}

    // ── Operand stack ─────────────────────────────────────────────────────────

    void push(Slot s) {
        if (__builtin_expect(sp >= nstack, 0))
            frame_detail::overflow(sp);
        stack[sp++] = s;
    }
    Slot pop() {
        if (__builtin_expect(sp == 0, 0)) frame_detail::underflow_pop();
        return stack[--sp];
    }
    Slot& peek(uint32_t depth = 0) {
        if (__builtin_expect(depth >= sp, 0))
            frame_detail::underflow_peek(depth, sp);
        return stack[sp - 1 - depth];
    }

    void push_int(int32_t v)  { push(Slot::from_int(v)); }
    void push_ref(ObjRef r)   { push(Slot::from_ref(r)); }
    void push_float(float f)  { push(Slot::from_float(f)); }

    int32_t pop_int()   { return pop().as_int(); }
    ObjRef  pop_ref()   { return pop().as_ref(); }
    float   pop_float() { return pop().as_float(); }

    // Longs and doubles occupy two stack slots (lo then hi, per JVM spec).
    // Single bounds check + single sp adjustment per long is measurably
    // cheaper than two pop()/push() calls — pop_long was ~3% of CPU on
    // long-heavy workloads (audio mix-time math, RMS timestamp checks).
    void push_long(int64_t v) {
        if (__builtin_expect(sp + 2 > nstack, 0))
            frame_detail::overflow(sp);
        Slot2 s = Slot2::from_long(v);
        stack[sp++].raw = s.lo;
        stack[sp++].raw = s.hi;
    }
    int64_t pop_long() {
        if (__builtin_expect(sp < 2, 0)) frame_detail::underflow_pop();
        Slot2 s;
        s.hi = stack[--sp].raw;
        s.lo = stack[--sp].raw;
        return s.as_long();
    }
    void push_double(double v) {
        if (__builtin_expect(sp + 2 > nstack, 0))
            frame_detail::overflow(sp);
        Slot2 s = Slot2::from_double(v);
        stack[sp++].raw = s.lo;
        stack[sp++].raw = s.hi;
    }
    double pop_double() {
        if (__builtin_expect(sp < 2, 0)) frame_detail::underflow_pop();
        Slot2 s;
        s.hi = stack[--sp].raw;
        s.lo = stack[--sp].raw;
        return s.as_double();
    }

    // ── Long in locals (two consecutive slots) ────────────────────────────────

    void set_long(uint16_t idx, int64_t v) {
        Slot2 s = Slot2::from_long(v);
        locals[idx    ].raw = s.lo;
        locals[idx + 1].raw = s.hi;
    }
    int64_t get_long(uint16_t idx) const {
        Slot2 s;
        s.lo = locals[idx    ].raw;
        s.hi = locals[idx + 1].raw;
        return s.as_long();
    }
    void set_double(uint16_t idx, double v) {
        Slot2 s = Slot2::from_double(v);
        locals[idx    ].raw = s.lo;
        locals[idx + 1].raw = s.hi;
    }
    double get_double(uint16_t idx) const {
        Slot2 s;
        s.lo = locals[idx    ].raw;
        s.hi = locals[idx + 1].raw;
        return s.as_double();
    }
};
