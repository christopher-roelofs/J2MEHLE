#include "heap.hpp"
#include "class_def.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

// ─── Helpers ─────────────────────────────────────────────────────────────────

// Round up to pointer alignment (8 bytes to keep HeapObject header aligned)
static constexpr size_t align8(size_t n) { return (n + 7u) & ~7u; }

static_assert(sizeof(HeapObject) % 8 == 0,
              "HeapObject header must be 8-byte aligned");

// ─── Construction ─────────────────────────────────────────────────────────────

Heap::Heap(size_t initial_threshold) : m_gc_threshold(initial_threshold) {
    // Index 0 is the null slot — never used for a real object.
    m_table.push_back(nullptr);
}

Heap::~Heap() {
    // Free everything still live. The handle table itself is a vector and
    // takes care of its own storage.
    for (uint32_t i = 1; i < m_table.size(); ++i) {
        if (m_table[i]) std::free(m_table[i]);
    }
}

// ─── Raw allocation ───────────────────────────────────────────────────────────

size_t Heap::object_size(const HeapObject* obj) {
    return align8(sizeof(HeapObject) + obj->data_words * sizeof(int32_t));
}

HeapObject* Heap::raw_alloc(size_t bytes) {
    size_t aligned = align8(bytes);
    auto* obj = static_cast<HeapObject*>(std::calloc(1, aligned));
    if (!obj) return nullptr;
    m_used += aligned;
    return obj;
}

ObjRef Heap::register_object(HeapObject* obj) {
    if (!m_freelist.empty()) {
        uint32_t idx = m_freelist.back();
        m_freelist.pop_back();
        m_table[idx] = obj;
        return static_cast<ObjRef>(idx);
    }
    uint32_t idx = static_cast<uint32_t>(m_table.size());
    m_table.push_back(obj);
    return static_cast<ObjRef>(idx);
}

// ─── Allocation API ──────────────────────────────────────────────────────────
//
// Each allocator follows the same pattern:
//   1. Check pressure → maybe run GC before we add more.
//   2. Try to allocate.
//   3. If calloc itself failed, run GC and retry once. Still failed → NULL_REF.
//
// Step 1 (maybe_gc) keeps long sessions from monotonically growing. Step 3
// (post-failure retry) handles the rare case where calloc returns null even
// before we hit the soft threshold.

ObjRef Heap::alloc_object(ClassDef* klass, uint32_t slot_count) {
    maybe_gc();
    size_t bytes = sizeof(HeapObject) + slot_count * sizeof(Slot);
    HeapObject* obj = raw_alloc(bytes);
    if (!obj) {
        gc();
        obj = raw_alloc(bytes);
        if (!obj) return NULL_REF;
    }

    obj->klass      = klass;
    obj->gc_flags   = 0;
    obj->data_words = slot_count;
    return register_object(obj);
}

ObjRef Heap::alloc_prim_array(ArrayType type, int32_t length, ClassDef* arr_klass) {
    if (length < 0)
        throw std::runtime_error("Negative array size");

    size_t elem_bytes;
    switch (type) {
        case ArrayType::Boolean:
        case ArrayType::Byte:    elem_bytes = 1; break;
        case ArrayType::Char:
        case ArrayType::Short:   elem_bytes = 2; break;
        case ArrayType::Float:
        case ArrayType::Int:     elem_bytes = 4; break;
        case ArrayType::Double:
        case ArrayType::Long:    elem_bytes = 8; break;
        default:                 elem_bytes = 4; break;
    }

    maybe_gc();

    // Header + int32_t length field + element data
    size_t data_bytes = sizeof(int32_t) + static_cast<size_t>(length) * elem_bytes;
    size_t total = sizeof(HeapObject) + data_bytes;

    HeapObject* obj = raw_alloc(total);
    if (!obj) {
        gc();
        obj = raw_alloc(total);
        if (!obj) return NULL_REF;
    }

    obj->klass      = arr_klass;
    // Primitive payload: the collector must not read these words as refs.
    // Guarded on the element type rather than set unconditionally — callers
    // have passed ArrayType::Ref through here, and mis-tagging such an array
    // would let the collector free objects it still points at.
    obj->gc_flags   = (type == ArrayType::Ref) ? 0u : HeapObject::kNoRefsBit;
    obj->data_words = static_cast<uint32_t>(align8(data_bytes) / sizeof(int32_t));
    obj->array_length() = length;
    return register_object(obj);
}

ObjRef Heap::alloc_ref_array(int32_t length, ClassDef* arr_klass) {
    if (length < 0)
        throw std::runtime_error("Negative array size");

    maybe_gc();

    size_t data_bytes = sizeof(int32_t) + static_cast<size_t>(length) * sizeof(Slot);
    size_t total = sizeof(HeapObject) + data_bytes;
    HeapObject* obj = raw_alloc(total);
    if (!obj) {
        gc();
        obj = raw_alloc(total);
        if (!obj) return NULL_REF;
    }

    obj->klass      = arr_klass;
    obj->gc_flags   = 0;
    obj->data_words = static_cast<uint32_t>(align8(data_bytes) / sizeof(int32_t));
    obj->array_length() = length;
    return register_object(obj);
}

ObjRef Heap::alloc_long_array(int32_t length, ClassDef* arr_klass) {
    if (length < 0)
        throw std::runtime_error("Negative array size");

    maybe_gc();

    size_t data_bytes = sizeof(int32_t) + static_cast<size_t>(length) * sizeof(int64_t);
    size_t total = sizeof(HeapObject) + data_bytes;
    HeapObject* obj = raw_alloc(total);
    if (!obj) {
        gc();
        obj = raw_alloc(total);
        if (!obj) return NULL_REF;
    }

    obj->klass      = arr_klass;
    obj->gc_flags   = HeapObject::kNoRefsBit;   // long[]/double[] payload
    obj->data_words = static_cast<uint32_t>(align8(data_bytes) / sizeof(int32_t));
    obj->array_length() = length;
    return register_object(obj);
}

// ─── Access ───────────────────────────────────────────────────────────────────

HeapObject* Heap::deref_slow(ObjRef ref) {
    throw std::runtime_error("InvalidRef:" + std::to_string(ref));
}

const HeapObject* Heap::deref_slow(ObjRef ref) const {
    throw std::runtime_error("InvalidRef:" + std::to_string(ref));
}

// ─── GC: mark-sweep ──────────────────────────────────────────────────────────

void Heap::mark(ObjRef ref) {
    if (ref == NULL_REF) return;
    if (ref >= m_table.size()) return;

    // Iterative, with an explicit worklist reused across cycles. This used to
    // recurse per edge, so a long linked list or a deep tree could overflow a
    // green thread's 1 MB C stack mid-collection.
    m_mark_stack.clear();
    m_mark_stack.push_back(ref);

    while (!m_mark_stack.empty()) {
        ObjRef cur = m_mark_stack.back();
        m_mark_stack.pop_back();

        HeapObject* obj = m_table[cur];
        if (!obj || obj->is_marked()) continue;
        obj->set_mark();

        // Primitive payload (byte[], int[], long[], …). Skipping it is both
        // correctness and speed: the guard used to be `!obj->klass`, but every
        // array gets a stub ClassDef from find_or_stub, so klass is never null
        // and the contents of every byte[] were being scanned as candidate
        // handles — pixel data and decompression buffers included. That cost a
        // pass over the whole payload per collection and falsely retained
        // whatever object a data word happened to alias.
        if (obj->has_no_refs()) continue;

        // Conservatively scan all data slots for refs. A proper precise GC
        // would consult ClassDef::ref_map; this is safe (may keep some ints
        // alive if they coincidentally match a live ObjRef, but never frees
        // a real ref).
        uint32_t n = obj->data_words;
        const Slot* slots = obj->field_slots();
        for (uint32_t i = 0; i < n; ++i) {
            ObjRef child = static_cast<ObjRef>(slots[i].raw);
            if (child != NULL_REF && child < m_table.size() && m_table[child] &&
                !m_table[child]->is_marked())
                m_mark_stack.push_back(child);
        }
    }
}

void Heap::sweep() {
    // Collect freed ObjRefs so we can fire native sweep callbacks AFTER
    // the table mutations are done. Native callbacks must not call back
    // into the heap (alloc/deref) during sweep — collecting first lets
    // us run them with the heap in a quiescent state.
    std::vector<ObjRef> freed;
    for (uint32_t i = 1; i < m_table.size(); ++i) {
        HeapObject* obj = m_table[i];
        if (!obj) continue;

        if (obj->is_marked()) {
            obj->clear_mark();
        } else {
            m_used -= object_size(obj);
            std::free(obj);
            m_table[i] = nullptr;
            m_freelist.push_back(i);
            freed.push_back(i);
        }
    }
    if (!m_sweep_callbacks.empty() && !freed.empty()) {
        for (auto& cb : m_sweep_callbacks)
            for (ObjRef r : freed) cb(r);
    }
}

void Heap::gc() {
    if (m_gc_disabled) return;
    if (m_gc_in_progress) return;
    if (m_root_sources.empty()) return;  // refuse to run with no roots — would
                                         // free every object on the heap

    m_gc_in_progress = true;
    size_t before = m_used;

    auto mark_fn = [this](ObjRef r) { this->mark(r); };
    for (auto& src : m_root_sources) src(mark_fn);
    sweep();

    m_gc_in_progress = false;

    // Visible only with J2ME_GC_TRACE=1. One line per cycle: bytes in/out
    // and the resulting threshold so we can spot run-away growth.
    if (const char* trace = std::getenv("J2ME_GC_TRACE"); trace && *trace == '1') {
        std::fprintf(stderr,
            "[gc] %zu KB → %zu KB live, threshold %zu KB\n",
            before / 1024, m_used / 1024, m_gc_threshold / 1024);
    }

    // If the live set is still close to the threshold, raise the bar so we
    // don't thrash. Cap at 64 MB so a runaway alloc loop still throws OOM
    // instead of consuming all RAM silently.
    if (m_used > m_gc_threshold * 3 / 4) {
        constexpr size_t cap = 64ull * 1024 * 1024;
        size_t doubled = m_used * 2;
        m_gc_threshold = doubled < cap ? doubled : cap;
    }
}

void Heap::gc(const std::vector<ObjRef>& roots) {
    if (m_gc_in_progress) return;
    m_gc_in_progress = true;
    for (ObjRef r : roots) mark(r);
    sweep();
    m_gc_in_progress = false;
}
