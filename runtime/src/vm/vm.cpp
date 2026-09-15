#include "vm.hpp"
#include "util/env.hpp"
#include <cstring>
#include <algorithm>
#include <stdexcept>
#include <variant>

// ─── Construction ─────────────────────────────────────────────────────────────

VM::VM(const std::string& jar_path)
    : m_jar(jar_path)
    , m_heap(32 * 1024 * 1024)
    , m_loader(m_jar)
{
    m_object_class = m_loader.find_or_stub("java/lang/Object");
    m_string_class = m_loader.find_or_stub("java/lang/String");
    if (m_string_class->instance_slot_count < 2)
        m_string_class->instance_slot_count = 2;
    register_default_roots();
}

VM::VM(const std::string& jar_path, const std::string& bios_jar_path)
    : m_jar(jar_path)
    , m_bios_jar(std::in_place, bios_jar_path)
    // BIOS adds ~788 framework classes whose <clinit>s eagerly allocate
    // (time-zone tables, default resource caches, etc.) — bump the heap.
    , m_heap(64 * 1024 * 1024)
    , m_loader(m_jar, *m_bios_jar)
{
    m_object_class = m_loader.find_or_stub("java/lang/Object");
    m_string_class = m_loader.find_or_stub("java/lang/String");
    if (m_string_class->instance_slot_count < 2)
        m_string_class->instance_slot_count = 2;
    register_default_roots();
}

// Register the always-on root sources: every running thread's frames,
// every loaded class's static fields, and the string intern pool. Native
// modules (graphics_natives, lcdui_natives, m3g_natives, natives) register
// their own ObjRef-keyed-map sources from their register_*() entry points.
void VM::register_default_roots() {
    m_heap.register_root_source([this](const Heap::MarkFn& mark) {
        // 1. Threads: java.lang.Thread refs + every frame's locals + operand
        //    stack. Conservative scan — every Slot is treated as a potential
        //    ObjRef, the Heap::mark filter sorts wheat from chaff.
        scheduler.for_each_thread([&](JavaThread* t) {
            if (t->java_ref != NULL_REF) mark(t->java_ref);
            if (t->wait_on != NULL_REF)  mark(t->wait_on);
            // locals/stack are raw pointers into t->slot_arena now, so the
            // counts come from the Frame rather than a vector's size. Scans
            // exactly the same slots as before: all of locals, and the live
            // part of the operand stack.
            for (Frame& f : t->frames) {
                for (uint32_t i = 0; i < f.nlocals; ++i)
                    mark(static_cast<ObjRef>(f.locals[i].raw));
                for (uint32_t i = 0; i < f.sp; ++i)
                    mark(static_cast<ObjRef>(f.stack[i].raw));
            }
        });

        // 2. Static fields of every loaded class.
        for (ClassDef* k : m_loader.all_classes()) {
            for (const Slot& s : k->static_values)
                mark(static_cast<ObjRef>(s.raw));
        }

        // 3. String intern pool. Every interned literal is reachable by the
        //    VM regardless of whether bytecode currently holds a reference.
        for (auto& kv : m_string_pool) mark(kv.second);
    });
}

// ─── Class initialization ─────────────────────────────────────────────────────

void VM::initialize_class(ClassDef* klass) {
    if (!klass || klass->initialized) return;
    if (m_clinit_started.count(klass)) return;
    m_clinit_started.insert(klass);

    // Initialize super first
    if (klass->super)
        initialize_class(klass->super);

    klass->initialized = true;

    MethodDef* clinit = klass->find_method("<clinit>", "()V");
    if (!clinit) return;
    invoke(clinit, klass, std::span<const Slot>{});
}

// ─── Exception matching ───────────────────────────────────────────────────────

bool VM::exception_matches(const JvmException& e,
                           const std::string& cn) const {
    // Real type first. When the throwable is a live heap object we know its
    // actual class, so walk the super chain and answer exactly — no
    // heuristics needed. This is the path a bytecode `athrow` takes; without
    // it a `throw new IOException()` only ever matched catch(Exception) and
    // friends, because the checks below compare *strings*.
    //
    // Without a BIOS jar the thrown class is usually a stub with no super,
    // in which case this still gets the exact-type case right and the
    // heuristics below cover the supertype cases.
    if (m_heap.valid(e.ref)) {
        if (const HeapObject* obj = m_heap.deref(e.ref); obj && obj->klass) {
            for (const ClassDef* c = obj->klass; c; c = c->super)
                if (c->name == cn) return true;
        }
    }

    // Match java/lang/Exception and java/lang/Throwable to all JvmExceptions,
    // and also match if the catch class's simple name equals the exception
    // message (best-effort — NullPointerException etc.).
    bool matches = (cn == "java/lang/Exception"   ||
                    cn == "java/lang/RuntimeException" ||
                    cn == "java/lang/Throwable"   ||
                    cn == "java/lang/Error"       ||
                    cn == "java/lang/Object");
    if (!matches && !e.message.empty()) {
        std::string simple = cn;
        auto slash = simple.rfind('/');
        if (slash != std::string::npos) simple = simple.substr(slash + 1);
        matches = (simple == e.message);
    }
    // Hard-coded subtype relations: our synthetic JvmExceptions don't carry
    // a real class hierarchy, so map common subclass relationships by hand.
    if (!matches && cn == "java/io/IOException") {
        matches = (e.message == "EOFException" ||
                   e.message == "FileNotFoundException" ||
                   e.message == "UTFDataFormatException" ||
                   e.message == "InterruptedIOException" ||
                   e.message == "IOException");
    }
    if (!matches && cn == "java/lang/RuntimeException") {
        matches = (e.message == "NullPointerException" ||
                   e.message == "ArrayIndexOutOfBoundsException" ||
                   e.message == "IndexOutOfBoundsException" ||
                   e.message == "ArithmeticException" ||
                   e.message == "ClassCastException" ||
                   e.message == "NumberFormatException" ||
                   e.message == "IllegalArgumentException" ||
                   e.message == "IllegalStateException");
    }
    if (!matches && cn == "java/lang/IndexOutOfBoundsException") {
        matches = (e.message == "ArrayIndexOutOfBoundsException" ||
                   e.message == "StringIndexOutOfBoundsException" ||
                   e.message == "IndexOutOfBoundsException");
    }
    if (!matches && cn == "javax/microedition/rms/RecordStoreException") {
        matches = (e.message == "RecordStoreNotFoundException" ||
                   e.message == "RecordStoreNotOpenException" ||
                   e.message == "RecordStoreFullException" ||
                   e.message == "InvalidRecordIDException" ||
                   e.message == "RecordStoreException");
    }
    return matches;
}

// ─── Object creation ──────────────────────────────────────────────────────────

// Allocate a java.lang.OutOfMemoryError instance and wrap in a JvmException
// so bytecode catch handlers can intercept (a plain std::runtime_error
// blows past the interpreter's exception handling and aborts the VM).
// Static class lookup uses find_or_stub so this works even without
// java/lang/OutOfMemoryError loaded.
[[noreturn]] static void throw_oom_static(VM& v, const char* msg) {
    ClassDef* exk = v.loader().find_or_stub("java/lang/OutOfMemoryError");
    // Allocate the exception itself directly via the heap to avoid a
    // recursive new_object call. If that *also* OOMs, we have nothing
    // left to do but bail with the C++ exception.
    ObjRef ex = v.heap().alloc_object(exk, 0);
    throw JvmException{ex, msg, {}};
}

ObjRef VM::new_object(ClassDef* klass) {
    initialize_class(klass);
    ObjRef ref = m_heap.alloc_object(klass, klass->instance_slot_count);
    if (ref == NULL_REF)
        throw_oom_static(*this, "OutOfMemoryError: heap exhausted");
    return ref;
}

ObjRef VM::new_string(const std::string& utf8) {
    auto it = m_string_pool.find(utf8);
    if (it != m_string_pool.end()) return it->second;

    // Allocate char array (Java chars are UTF-16; we store raw bytes for now
    // since CLDC games are ASCII/Latin-1).
    ObjRef char_arr = m_heap.alloc_prim_array(
        ArrayType::Char,
        static_cast<int32_t>(utf8.size()),
        m_loader.find_or_stub("[C"));
    if (char_arr == NULL_REF)
        throw_oom_static(*this, "OutOfMemoryError: char[] for new_string");

    HeapObject* arr = m_heap.deref(char_arr);
    uint16_t* chars = arr->array_shorts();
    for (size_t i = 0; i < utf8.size(); ++i)
        chars[i] = static_cast<uint8_t>(utf8[i]);

    // Allocate String object with two fields: char[] value, int count
    // (simplified layout — real java.lang.String has more, but games access
    // it only through String methods which we implement natively)
    ObjRef str = m_heap.alloc_object(m_string_class, 2);
    if (str == NULL_REF) throw_oom_static(*this, "OutOfMemoryError: new_string");

    HeapObject* sobj = m_heap.deref(str);
    sobj->field(0) = Slot::from_ref(char_arr);
    sobj->field(1) = Slot::from_int(static_cast<int32_t>(utf8.size()));

    m_string_pool[utf8] = str;
    return str;
}

std::string VM::string_value(ObjRef ref) {
    if (ref == NULL_REF) return "(null)";
    HeapObject* sobj = m_heap.deref(ref);
    if (!sobj) return "(null)";

    // Objects without fields (stub exceptions, non-String objects) have no char array
    if (sobj->data_words == 0) return "";

    ObjRef char_arr = sobj->field(0).as_ref();
    if (char_arr == NULL_REF) return "";

    HeapObject* arr  = m_heap.deref(char_arr);
    if (!arr) return "";
    int32_t  len    = arr->array_length();
    if (len <= 0) return "";
    // Clamp: Java char[] length is bounded by heap size; anything above a
    // megabyte-ish here is heap corruption — don't trust it.
    if (len > (1 << 24)) len = 0;
    // Respect the String's count field (field(1)) as the logical length,
    // since games may grow the char[] beyond count.
    int32_t str_len = sobj->data_words >= 2 ? sobj->field(1).as_int() : len;
    if (str_len < 0 || str_len > len) str_len = len;
    uint16_t* chars = arr->array_shorts();

    std::string out;
    out.reserve(str_len);
    for (int32_t i = 0; i < str_len; ++i)
        out += static_cast<char>(chars[i] & 0xFF);
    return out;
}

// ─── Constant pool resolution ─────────────────────────────────────────────────

static inline uint64_t cp_cache_key(const ClassFile& cf, uint16_t idx) {
    return (reinterpret_cast<uintptr_t>(&cf) << 16) | idx;
}

ClassDef* VM::resolve_class(const ClassFile& cf, uint16_t idx) {
    // Per-ClassFile cache, see resolved_fields for the pattern.
    ClassDef*& slot = cf.resolved_classes[idx];
    if (slot) return slot;

    const auto& entry = cf.constant_pool.at(idx);
    const auto* cls   = std::get_if<CpClass>(&entry);
    if (!cls) throw std::runtime_error("Expected CpClass at cp[" + std::to_string(idx) + "]");
    slot = m_loader.find_or_stub(cf.utf8(cls->name_index));
    return slot;
}

VM::FieldRef VM::resolve_field_slow(const ClassFile& cf, uint16_t idx) {
    // Fast path (cache hit) is in vm.hpp so it inlines at each call site.
    // This is the cold path: walk the class hierarchy, install in the
    // per-CP cache, return.
    auto& slot = cf.resolved_fields[idx];

    const auto& entry = cf.constant_pool.at(idx);

    uint16_t class_idx, nat_idx;
    if (auto* fr = std::get_if<CpFieldref>(&entry)) {
        class_idx = fr->class_index;
        nat_idx   = fr->name_and_type_index;
    } else {
        throw std::runtime_error("Expected Fieldref at cp[" + std::to_string(idx) + "]");
    }

    ClassDef* klass = resolve_class(cf, class_idx);
    const auto& nat = cf.cp<CpNameAndType>(nat_idx);
    const std::string& name = cf.utf8(nat.name_index);
    const std::string& desc = cf.utf8(nat.descriptor_index);

    // Walk the class hierarchy to find the field (it may be in a super).
    ClassDef* cur = klass;
    while (cur) {
        if (auto* fd = cur->find_field(name, desc)) {
            slot = {cur, fd};
            return {cur, fd};
        }
        cur = cur->super;
    }

    // Not found: create a stub field so execution can continue
    FieldDef stub;
    stub.name         = name;
    stub.descriptor   = desc;
    stub.access_flags = AccessFlags::PUBLIC;
    stub.slot_index   = static_cast<uint32_t>(klass->static_fields.size());
    klass->static_fields.push_back(stub);
    klass->static_values.push_back(Slot{});
    slot = {klass, &klass->static_fields.back()};
    return {slot.first, slot.second};
}

VM::MethodRef VM::resolve_method_slow(const ClassFile& cf, uint16_t idx) {
    // See resolve_field_slow — fast path lives in the header.
    auto& slot = cf.resolved_methods[idx];

    const auto& entry = cf.constant_pool.at(idx);

    uint16_t class_idx, nat_idx;
    if (auto* mr = std::get_if<CpMethodref>(&entry)) {
        class_idx = mr->class_index;
        nat_idx   = mr->name_and_type_index;
    } else if (auto* im = std::get_if<CpIfaceMethod>(&entry)) {
        class_idx = im->class_index;
        nat_idx   = im->name_and_type_index;
    } else {
        throw std::runtime_error("Expected Methodref at cp[" + std::to_string(idx) + "]");
    }

    ClassDef* klass = resolve_class(cf, class_idx);
    const auto& nat = cf.cp<CpNameAndType>(nat_idx);
    const std::string& name = cf.utf8(nat.name_index);
    const std::string& desc = cf.utf8(nat.descriptor_index);

    if (auto* md = klass->resolve_virtual(name, desc)) {
        slot = {klass, md};
        return {klass, md};
    }

    // Stub: add a native method that returns a zero/null value of the right
    // type so the caller's stack stays consistent even before we implement it.
    auto ret = desc::ret_type(desc);
    std::string full = klass->name + "." + name + desc;
    m_loader.register_native(klass->name, name, desc,
        [full, ret](VM&, Frame& f, std::span<Slot>) {
            fprintf(stderr, "[stub] %s\n", full.c_str());
            switch (ret) {
                case MethodDef::RetType::Int:    f.push_int(0);      break;
                case MethodDef::RetType::Long:   f.push_long(0);     break;
                case MethodDef::RetType::Float:  f.push_float(0.0f); break;
                case MethodDef::RetType::Ref:    f.push_ref(NULL_REF); break;
                default: break;  // Void, Double
            }
        });
    slot = {klass, klass->find_method(name, desc)};
    return {slot.first, slot.second};
}

// ─── Invocation ───────────────────────────────────────────────────────────────

// Copy the 0, 1, or 2 return slots out of a completed frame, per the method's
// return type. `out` must have room for 2. Returns how many were written.
static uint32_t slots_from_frame(const Frame& fr, MethodDef* method, Slot* out) {
    using RT = MethodDef::RetType;
    switch (method->ret_type) {
    case RT::Void:
        return 0;
    case RT::Long:
    case RT::Double:
        if (fr.sp >= 2) {
            out[0] = fr.stack[fr.sp - 2];   // lo
            out[1] = fr.stack[fr.sp - 1];   // hi
            return 2;
        }
        break;
    default:  // Int, Float, Ref
        if (fr.sp >= 1) {
            out[0] = fr.stack[fr.sp - 1];
            return 1;
        }
        break;
    }
    // Debug: log when a non-void method returns 0 slots (unexpected)
    fprintf(stderr, "[vm] WARNING: %s.%s%s ret=%d sp=%u returned 0 slots!\n",
            method->owner ? method->owner->name.c_str() : "?",
            method->name.c_str(), method->descriptor.c_str(),
            (int)method->ret_type, fr.sp);
    return 0;
}

// ─── Slot arena scope ────────────────────────────────────────────────────────
// Bump-allocates a frame's locals + operand stack out of the running thread's
// arena and rewinds on scope exit — including when an exception unwinds
// through it, which is what keeps the arena balanced on the throw path.
namespace {
struct SlotScope {
    JavaThread* t;
    uint32_t    saved;

    explicit SlotScope(JavaThread* th) : t(th), saved(th->slot_top) {}
    ~SlotScope() { t->slot_top = saved; }
    SlotScope(const SlotScope&)            = delete;
    SlotScope& operator=(const SlotScope&) = delete;

    // Returns nullptr when the arena is exhausted.
    Slot* alloc(uint32_t n) {
        if (static_cast<size_t>(t->slot_top) + n > t->slot_arena.size())
            return nullptr;
        Slot* p = t->slot_arena.data() + t->slot_top;
        t->slot_top += n;
        // Frames must start zeroed. The GC scans every local conservatively,
        // so a leftover slot from a previously popped frame could otherwise
        // resurrect a stale ObjRef — and bytecode reading an uninitialised
        // local should see 0, as it did when locals were a fresh vector.
        std::memset(p, 0, static_cast<size_t>(n) * sizeof(Slot));
        return p;
    }
};
}  // namespace

// Operand-stack slots handed to a native's scratch Frame. Natives push at
// most a long/double (2 slots); 8 leaves headroom for the few that stage
// intermediate values.
static constexpr uint32_t kNativeFrameSlots = 8;

[[noreturn]] static void throw_stack_overflow(VM& v, MethodDef* method) {
    ClassDef* k  = v.loader().find_or_stub("java/lang/StackOverflowError");
    ObjRef    ex = v.heap().alloc_object(k, 0);
    throw JvmException{ex, "StackOverflowError",
                       method ? method->name : std::string{}};
}

std::vector<Slot> VM::invoke(MethodDef* method, ClassDef* klass,
                             std::vector<Slot> args) {
    return invoke(method, klass, std::span<const Slot>(args));
}

// Thin wrapper kept for the ~30 native call sites that want a vector back
// (only one of them actually reads it). The interpreter goes straight to
// invoke_into so a Java-to-Java call allocates nothing.
std::vector<Slot> VM::invoke(MethodDef* method, ClassDef* klass,
                             std::span<const Slot> args) {
    Slot out[2];
    uint32_t n = invoke_into(method, klass, args, out);
    return std::vector<Slot>(out, out + n);
}

uint32_t VM::invoke_into(MethodDef* method, ClassDef* klass,
                         std::span<const Slot> args, Slot* out) {
    // Method-invocation tracer. J2ME_TRACE_INVOKE=1 prints every call;
    // a non-empty value other than "1" treats it as a comma-separated
    // prefix include list. Each prefix matches against "klass.method<desc>",
    // so "game" filters by class, "k.a(I)Z" pins exactly one signature, and
    // "m.a" matches every overload of m.a regardless of descriptor.
    if (const char* tr = J2ME_ENV("J2ME_TRACE_INVOKE")) {
        bool emit = true;
        if (tr[0] != '\0' && std::strcmp(tr, "1") != 0) {
            emit = false;
            std::string full = klass->name + "." + method->name + method->descriptor;
            std::string prefixes = tr;
            size_t start = 0;
            while (start < prefixes.size()) {
                size_t end = prefixes.find(',', start);
                if (end == std::string::npos) end = prefixes.size();
                std::string p = prefixes.substr(start, end - start);
                if (!p.empty() && full.compare(0, p.size(), p) == 0) {
                    emit = true; break;
                }
                start = end + 1;
            }
        }
        if (emit) {
            std::fprintf(stderr, "[invoke] %s.%s%s\n",
                         klass->name.c_str(),
                         method->name.c_str(),
                         method->descriptor.c_str());
        }
    }

    // Targeted arg dump: J2ME_TRACE_ARGS=klass.method<desc>[,...] — prints each
    // call's int args. For diagnosing scene-transition loops where the *value*
    // passed matters, not just the call site.
    if (const char* targ = J2ME_ENV("J2ME_TRACE_ARGS")) {
        std::string full = klass->name + "." + method->name + method->descriptor;
        std::string prefixes = targ;
        size_t start = 0;
        while (start < prefixes.size()) {
            size_t end = prefixes.find(',', start);
            if (end == std::string::npos) end = prefixes.size();
            std::string p = prefixes.substr(start, end - start);
            if (!p.empty() && full == p) {
                std::fprintf(stderr, "[args] %s(", full.c_str());
                // skip args[0] for non-static (this); print the rest as ints.
                size_t off = method->is_static() ? 0 : 1;
                for (size_t i = off; i < args.size(); ++i) {
                    if (i > off) std::fprintf(stderr, ", ");
                    std::fprintf(stderr, "%d", args[i].as_int());
                }
                std::fprintf(stderr, ")\n");
                break;
            }
            start = end + 1;
        }
    }

    // Every frame's locals + operand stack come out of the running thread's
    // slot arena. The scope rewinds the bump pointer on the way out, normal
    // return or exception alike.
    JavaThread* self = scheduler.current();
    if (!self)
        throw std::runtime_error("invoke() with no current thread: " +
                                 klass->name + "." + method->name);
    SlotScope scope(self);

    if (method->is_native()) {
        if (!method->native_impl)
            throw std::runtime_error("Unimplemented native: " +
                                     klass->name + "." + method->name + method->descriptor);
        Slot* slots = scope.alloc(kNativeFrameSlots);
        if (!slots) throw_stack_overflow(*this, method);
        Frame tmp(method, klass, slots, /*n_locals=*/0, kNativeFrameSlots);
        // native_impl takes span<Slot>; cast away const — natives may reuse
        // the buffer but our interpreter owns the backing memory.
        method->native_impl(*this, tmp,
                            std::span<Slot>(const_cast<Slot*>(args.data()), args.size()));
        return slots_from_frame(tmp, method, out);
    }

    if (!method->code)
        throw std::runtime_error("Abstract method called: " +
                                 klass->name + "." + method->name);

    const uint32_t n_locals = method->code->max_locals;
    const uint32_t n_stack  = method->code->max_stack;
    Slot* slots = scope.alloc(n_locals + n_stack);
    if (!slots) throw_stack_overflow(*this, method);
    Frame frame(method, klass, slots, n_locals, n_stack);
    // Copy args into locals. Clamped: a descriptor claiming more argument
    // slots than max_locals would otherwise write straight through into the
    // operand stack area (and, before the arena, off the end of a vector).
    size_t n_args = args.size() < n_locals ? args.size() : n_locals;
    for (size_t i = 0; i < n_args; ++i)
        frame.locals[i] = args[i];

    auto& stk = call_stack();
    stk.push_back(frame);
    try {
        exec_frame(stk.back());
    } catch (...) {
        // Exception propagating out of exec_frame: pop our frame first so
        // the caller's stk.back() resolves to the right outer frame.
        // Without this, subsequent invokes see a leaked frame and use it
        // as their "caller" — corrupting locals/sp of whichever frame
        // catches the exception downstream. Hit by Wolfenstein RPG when
        // openRecordStore throws RecordStoreNotFoundException through t.a.
        stk.pop_back();
        throw;
    }
    // Frame is trivially copyable and owns nothing; its slots stay valid
    // until `scope` rewinds the arena at the end of this function, which is
    // after slots_from_frame has read the return value out of them.
    Frame completed = stk.back();
    stk.pop_back();

    uint32_t n_ret = slots_from_frame(completed, method, out);
    // Optional: dump return value (int/long only) for matching prefixes.
    // Useful when the value depends on game data and you want to see what
    // came back from a getter. Format: J2ME_TRACE_RET='klass.method...'
    if (const char* tr = J2ME_ENV("J2ME_TRACE_RET")) {
        if (n_ret > 0) {
            std::string full = klass->name + "." + method->name + method->descriptor;
            std::string prefixes = tr;
            size_t s = 0;
            while (s < prefixes.size()) {
                size_t e = prefixes.find(',', s);
                if (e == std::string::npos) e = prefixes.size();
                std::string p = prefixes.substr(s, e - s);
                if (!p.empty() && full.compare(0, p.size(), p) == 0) {
                    std::fprintf(stderr, "[ret] %s -> %d\n",
                                 full.c_str(), out[0].as_int());
                    break;
                }
                s = e + 1;
            }
        }
    }
    return n_ret;
}

// ─── set_static ──────────────────────────────────────────────────────────────

void VM::set_static(const std::string& class_name, const std::string& field_name,
                    const std::string& desc, Slot value) {
    ClassDef* klass = m_loader.find_or_stub(class_name);
    FieldDef* fd    = klass->find_field(field_name, desc);
    if (fd) {
        klass->static_slot(fd->slot_index) = value;
        return;
    }
    // Field not yet seen — create it
    FieldDef nfd;
    nfd.name         = field_name;
    nfd.descriptor   = desc;
    nfd.access_flags = AccessFlags::PUBLIC | AccessFlags::STATIC;
    nfd.slot_index   = static_cast<uint32_t>(klass->static_values.size());
    klass->static_fields.push_back(nfd);
    klass->static_values.push_back(value);
}

// ─── run ─────────────────────────────────────────────────────────────────────

void VM::run(const std::string& midlet_class) {
    std::string class_name = midlet_class;
    std::replace(class_name.begin(), class_name.end(), '.', '/');
    ClassDef* klass = m_loader.find(class_name);
    if (!klass) throw std::runtime_error("MIDlet class not found: " + midlet_class);

    // Spawn a green thread that drives the MIDlet lifecycle (<init> →
    // startApp) on its own C stack. Any Thread.start() calls made during
    // <init> or startApp land in the scheduler's ready queue and run when
    // this thread yields via Thread.sleep() or Object.wait().
    scheduler.spawn(NULL_REF, [this, klass, class_name]() {
        initialize_class(klass);
        ObjRef midlet_obj = new_object(klass);
        fprintf(stderr, "[survey] midlet-constructed: %s\n", class_name.c_str());

        if (auto* init = klass->resolve_virtual("<init>", "()V"))
            invoke(init, klass, std::vector<Slot>{Slot::from_ref(midlet_obj)});

        MethodDef* startApp = klass->resolve_virtual("startApp", "()V");
        if (!startApp) throw std::runtime_error("startApp not found");

        fprintf(stderr, "[survey] startApp-entered round=0\n");
        invoke(startApp, klass, std::vector<Slot>{Slot::from_ref(midlet_obj)});
        fprintf(stderr, "[survey] startApp-returned round=0\n");

        // Stay alive as the system event-pump thread. Real J2ME AMS keeps
        // the MIDlet running after startApp returns so Form/Alert menus
        // driven by CommandListener (Anno 1503's title screen) still get
        // events even when the game's worker thread has exited. Calling
        // Thread.yield() in a loop reuses our existing yield native which
        // cooperatively swaps to other Ready threads, pumps SDL, dispatches
        // keyPressed/pointerPressed to the current Displayable, and throws
        // QuitRequest on SDL_QUIT — all the lifecycle handling we need.
        ClassDef* thread_klass = m_loader.find_or_stub("java/lang/Thread");
        MethodDef* yield_m = thread_klass
            ? thread_klass->find_method("yield", "()V") : nullptr;
        fprintf(stderr, "[bootstrap] event-pump: thread_klass=%p yield_m=%p\n",
                (void*)thread_klass, (void*)yield_m);
        if (yield_m) {
            // 100 ms instead of 15 ms: this loop only needs to drain SDL
            // events + dispatch keyPressed to whatever Displayable is
            // current. At 15 ms it cycled ~66×/sec sem_post/sem_wait pairs
            // on Android's pthread-backed cooperative scheduler, which
            // competed with the game's worker thread for CPU and starved
            // its paint loop (Spore came up white on Android). 10 Hz is
            // plenty for menu screens that just wait on user input.
            while (true) {
                invoke(yield_m, thread_klass, std::vector<Slot>{});
                scheduler.sleep_current(100);
            }
        } else {
            fprintf(stderr, "[bootstrap] no Thread.yield — exiting\n");
        }
    });

    scheduler.run_to_completion();
}
