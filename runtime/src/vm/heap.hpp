#pragma once
#include "object.hpp"
#include "value.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

// ─── Heap ────────────────────────────────────────────────────────────────────
// Handle-table GC heap.
//
// ObjRef is an index into m_table (1-based; 0 = null).
// Each entry is either a live HeapObject* or nullptr (freed/never used).
//
// Allocation: per-object malloc/free. Reclamation via mark-sweep GC.
// GC is auto-triggered when m_used crosses m_gc_threshold; the threshold
// scales up after each cycle to avoid thrashing on workloads that keep
// most of the heap live.

class Heap {
public:
    explicit Heap(size_t initial_threshold = 8 * 1024 * 1024);
    ~Heap();

    // ── Allocation ───────────────────────────────────────────────────────────

    // Allocate a plain object with `slot_count` field slots.
    // Returns NULL_REF on OOM (you should GC and retry or throw OutOfMemory).
    ObjRef alloc_object(ClassDef* klass, uint32_t slot_count);

    // Allocate a primitive array (boolean/byte/char/short/int/float arrays).
    ObjRef alloc_prim_array(ArrayType type, int32_t length, ClassDef* arr_klass);

    // Allocate a reference array (Object[], String[], etc.).
    ObjRef alloc_ref_array(int32_t length, ClassDef* arr_klass);

    // Allocate a long/double array.
    ObjRef alloc_long_array(int32_t length, ClassDef* arr_klass);

    // ── Access ───────────────────────────────────────────────────────────────
    // Inlined hot-path: every getfield/putfield/arraystore funnels through
    // deref. Definition in the header so the compiler can inline the check.
    // Out-of-range refs throw — rare in correct code, so the slow path is
    // fine in a non-inline helper.

    [[gnu::always_inline]] HeapObject* deref(ObjRef ref) {
        if (__builtin_expect(ref == NULL_REF, 0)) return nullptr;
        if (__builtin_expect(ref >= m_table.size(), 0))
            return deref_slow(ref);
        return m_table[ref];
    }
    [[gnu::always_inline]] const HeapObject* deref(ObjRef ref) const {
        if (__builtin_expect(ref == NULL_REF, 0)) return nullptr;
        if (__builtin_expect(ref >= m_table.size(), 0))
            return deref_slow(ref);
        return m_table[ref];
    }

    bool is_null(ObjRef ref) const { return ref == NULL_REF; }
    bool valid(ObjRef ref)   const { return ref != NULL_REF && ref < m_table.size(); }

    // ── GC ───────────────────────────────────────────────────────────────────
    // Conservative mark-sweep. Roots are gathered by registered RootCollector
    // callbacks — the VM registers one for frames + statics + string pool;
    // each native module with an ObjRef-keyed map registers one for its keys.

    using MarkFn       = std::function<void(ObjRef)>;
    using RootCollector = std::function<void(const MarkFn&)>;

    void register_root_source(RootCollector c) {
        m_root_sources.push_back(std::move(c));
    }

    // Sweep callbacks fire after each GC sweep, once per freed ObjRef.
    // Native modules that key state by ObjRef (g_string_buffers, g_images,
    // …) register one of these so their entries are dropped before the
    // handle slot can be recycled by a subsequent alloc — otherwise a
    // freshly allocated object reusing the slot would see stale native
    // state through the leftover map entry.
    using FreedFn = std::function<void(ObjRef)>;
    void register_sweep_callback(FreedFn cb) {
        m_sweep_callbacks.push_back(std::move(cb));
    }

    // Run a GC cycle using all registered root sources.
    void gc();

    // Explicit-roots overload for tests / one-off callers.
    void gc(const std::vector<ObjRef>& roots);

    // Auto-trigger hook called from the alloc fast path.
    void maybe_gc() {
        if (m_used > m_gc_threshold) { gc(); return; }
        if (m_force_every && ++m_alloc_counter >= m_force_every) {
            m_alloc_counter = 0;
            gc();
        }
    }

    // Force a GC every N allocations regardless of pressure. For testing
    // root coverage on workloads whose Java heap is small enough that
    // pressure-based collection never fires.
    void force_gc_every(uint32_t n) { m_force_every = n; m_alloc_counter = 0; }

    size_t used_bytes()      const { return m_used; }
    size_t gc_threshold()    const { return m_gc_threshold; }
    void   set_gc_threshold(size_t bytes) { m_gc_threshold = bytes; }
    void   disable_gc()      { m_gc_disabled = true; }

private:
    // Out-of-range deref: throws. Non-inlined so the hot path stays small.
    HeapObject* deref_slow(ObjRef ref);
    const HeapObject* deref_slow(ObjRef ref) const;

    // Internal allocation
    HeapObject* raw_alloc(size_t bytes);
    static size_t object_size(const HeapObject* obj);

    // GC phases
    void mark(ObjRef ref);
    void sweep();

    // Register a new HeapObject* in the handle table, return its ObjRef
    ObjRef register_object(HeapObject* obj);

    std::vector<HeapObject*> m_table;    // index 0 is unused (null slot)
    std::vector<uint32_t>    m_freelist; // recycled table indices

    size_t   m_used           = 0;
    size_t   m_gc_threshold;
    uint32_t m_force_every    = 0;  // 0 = disabled; otherwise GC every N allocs
    uint32_t m_alloc_counter  = 0;
    bool     m_gc_disabled    = false;
    bool     m_gc_in_progress = false;

    // Worklist for the iterative mark phase. A member so its capacity is
    // reused across collections instead of reallocated each cycle.
    std::vector<ObjRef>        m_mark_stack;

    std::vector<RootCollector> m_root_sources;
    std::vector<FreedFn>       m_sweep_callbacks;
};
