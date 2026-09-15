#pragma once
#include "heap.hpp"
#include "class_def.hpp"
#include "class_loader.hpp"
#include "frame.hpp"
#include "scheduler.hpp"
#include "stub_registry.hpp"
#include "util/jar.hpp"

#include <deque>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// ─── JvmException ────────────────────────────────────────────────────────────
// Thrown from the interpreter when the bytecode executes athrow.
// Carries the ObjRef of the Throwable object on the heap.
struct JvmException {
    ObjRef ref;
    std::string message;   // cached for C++ error reporting
    std::string location;  // first frame that annotated the throw site
};

// Thrown when the user closes the window.  This is a C++ exception that
// cannot be caught by Java try-catch blocks — it bypasses the interpreter's
// exception handling entirely.
struct QuitRequest {};

// ─── VM ──────────────────────────────────────────────────────────────────────

class VM {
public:
    explicit VM(const std::string& jar_path);

    // Game jar + BIOS jar (phoneME-style framework classes). Classes in the
    // game jar shadow BIOS names on collision.
    VM(const std::string& jar_path, const std::string& bios_jar_path);

    // Run the MIDlet: find the main class, call startApp().
    void run(const std::string& midlet_class);

    // ── Execution ─────────────────────────────────────────────────────────────

    // Invoke a method. Args are passed in locals[0..n] order (this first for
    // virtual). Returns 0, 1, or 2 slots (2 for long/double).
    std::vector<Slot> invoke(MethodDef* method, ClassDef* klass,
                             std::vector<Slot> args);
    // Hot-path overload: args already contiguous in memory (typically the
    // caller's operand stack). Avoids per-call std::vector allocation.
    std::vector<Slot> invoke(MethodDef* method, ClassDef* klass,
                             std::span<const Slot> args);

    // Allocation-free invoke: writes the 0/1/2 return slots into `out` (which
    // must have room for 2) and returns how many were written. Both invoke()
    // overloads are thin wrappers; the interpreter calls this directly so a
    // Java-to-Java call allocates nothing at all.
    uint32_t invoke_into(MethodDef* method, ClassDef* klass,
                         std::span<const Slot> args, Slot* out);

    // ── Class lifecycle ───────────────────────────────────────────────────────

    // Run <clinit> if it hasn't been run yet for this class.
    void initialize_class(ClassDef* klass);

    // ── Object creation ───────────────────────────────────────────────────────

    // Allocate a new instance; does NOT call <init>.
    ObjRef new_object(ClassDef* klass);

    // Allocate + populate a java.lang.String from a C++ string.
    ObjRef new_string(const std::string& utf8);

    // Get the underlying C++ string from a heap String object.
    std::string string_value(ObjRef ref);

    // Does a Java catch clause of type `catch_class_name` (slash form)
    // catch `e`? JvmException carries no real class hierarchy, so this is
    // the shared best-effort heuristic used by both the interpreter's
    // exception-table walk and AOT-compiled method bodies.
    bool exception_matches(const JvmException& e,
                           const std::string& catch_class_name) const;

    // Run the interpreter's built-in fast-path implementation of a native
    // (Math.max, System.currentTimeMillis, Vector.size, …) if one exists for
    // `method`. Args are the top `total_slots` slots of `f`'s operand stack;
    // on success they have been replaced by the result. Returns false when
    // no fast path applies (caller falls back to invoke()). Exposed so
    // AOT-compiled code dispatches exactly like the interpreter.
    bool fast_native(Frame& f, MethodDef* method, ClassDef* klass,
                     uint32_t total_slots);

    // ── Constant pool resolution (called by interpreter) ─────────────────────

    // Resolve a class reference from the current class's CP.
    ClassDef* resolve_class(const ClassFile& cf, uint16_t cp_idx);

    // Resolve a field reference; also returns the owning class. The fast
    // path (cache hit) is header-inlined so each GETFIELD/PUTFIELD site
    // becomes a couple of loads + null check; the slow path is outlined.
    struct FieldRef { ClassDef* klass; FieldDef* field; };
    FieldRef resolve_field_slow(const ClassFile& cf, uint16_t cp_idx);
    FieldRef resolve_field(const ClassFile& cf, uint16_t cp_idx) {
        auto& slot = cf.resolved_fields[cp_idx];
        if (slot.first) return {slot.first, slot.second};
        return resolve_field_slow(cf, cp_idx);
    }

    // Resolve a method reference (for invokestatic / invokespecial).
    struct MethodRef { ClassDef* klass; MethodDef* method; };
    MethodRef resolve_method_slow(const ClassFile& cf, uint16_t cp_idx);
    MethodRef resolve_method(const ClassFile& cf, uint16_t cp_idx) {
        auto& slot = cf.resolved_methods[cp_idx];
        if (slot.first) return {slot.first, slot.second};
        return resolve_method_slow(cf, cp_idx);
    }

    // ── Accessors ─────────────────────────────────────────────────────────────

    Heap&        heap()    { return m_heap; }
    ClassLoader& loader()  { return m_loader; }

    // The class representing java/lang/String (interned at startup).
    ClassDef*    string_class()  { return m_string_class; }
    ClassDef*    object_class()  { return m_object_class; }

    // ── Native method registry ────────────────────────────────────────────────
    // Called before run() to register MIDP implementations.
    void register_native(const std::string& cls, const std::string& name,
                         const std::string& desc, NativeFunc fn) {
        m_loader.register_native(cls, name, desc, std::move(fn));
    }

    // Like register_native but defers to any existing bytecode impl (BIOS or
    // game-provided). Use this for "reference" implementations of framework
    // classes (Hashtable, Vector, etc.) that a BIOS would otherwise provide.
    // Without BIOS our impl fills in; with BIOS the real Java code runs.
    void register_fallback(const std::string& cls, const std::string& name,
                           const std::string& desc, NativeFunc fn) {
        m_loader.register_native(cls, name, desc, std::move(fn),
                                 ClassLoader::BindMode::FillGap);
    }

    // Register a no-op / spec-legal default (e.g. platformRequest → false,
    // Controllable.getControl → null). Logs first call + counts hits for the
    // end-of-run report. `note` should briefly explain why the default is
    // spec-correct.
    void register_noop(const std::string& cls, const std::string& name,
                       const std::string& desc, const char* note, NativeFunc fn) {
        m_loader.register_native(cls, name, desc,
            wrap_stub(StubKind::Noop,
                      cls + "." + name + desc, note, std::move(fn)),
            ClassLoader::BindMode::FillGap);
    }

    // Register a placeholder — returns a plausible value but doesn't do the
    // real work (e.g. setMediaTime echoing the requested time without seeking).
    // `note` should say exactly what's faked so future-us can revisit.
    void register_stub(const std::string& cls, const std::string& name,
                       const std::string& desc, const char* note, NativeFunc fn) {
        m_loader.register_native(cls, name, desc,
            wrap_stub(StubKind::Placeholder,
                      cls + "." + name + desc, note, std::move(fn)),
            ClassLoader::BindMode::FillGap);
    }

    // Pre-set a static field (creates it if missing). Used to init System.out etc.
    void set_static(const std::string& class_name, const std::string& field_name,
                    const std::string& desc, Slot value);

private:
    JarFile                m_jar;
    std::optional<JarFile> m_bios_jar;
    Heap                   m_heap;
    ClassLoader            m_loader;

    ClassDef*   m_string_class = nullptr;
    ClassDef*   m_object_class = nullptr;

    // String intern pool: C++ string → ObjRef of heap String
    std::unordered_map<std::string, ObjRef> m_string_pool;

    // Classes whose <clinit> has been started (to prevent re-entry)
    std::unordered_set<ClassDef*> m_clinit_started;

    // Resolution caches — hot path, avoid per-invoke CP walks + utf8 lookups.
    // Keyed by (ClassFile*, cp_idx) packed into 64 bits.
    std::unordered_map<uint64_t, MethodRef> m_method_cache;
    std::unordered_map<uint64_t, FieldRef>  m_field_cache;
    std::unordered_map<uint64_t, ClassDef*> m_class_cache;

    // Monomorphic inline cache for invokevirtual. Key = (cf_ptr, cp_idx).
    // Value = (last_seen_this_klass, resolved_method). On hit, we skip the
    // linear resolve_virtual walk.
    struct VICacheEntry { ClassDef* klass; MethodDef* method; };
    std::unordered_map<uint64_t, VICacheEntry> m_vi_cache;

public:
    // Accessor for the inline cache (used by interpreter hot path).
    MethodDef* vi_lookup(uint64_t key, ClassDef* actual, MethodDef* fallback) {
        auto it = m_vi_cache.find(key);
        if (it != m_vi_cache.end() && it->second.klass == actual)
            return it->second.method;
        MethodDef* resolved = actual ? actual->resolve_virtual(
                                         fallback->name, fallback->descriptor)
                                     : fallback;
        if (!resolved) resolved = fallback;
        m_vi_cache[key] = {actual, resolved};
        return resolved;
    }
private:

public:
    // The green-thread scheduler. Each Java thread has its own C stack +
    // frame deque; only one executes at a time (cooperative switching on
    // sleep/wait/notify). This replaces the old single-threaded model that
    // deferred Thread.start() until startApp() returned.
    Scheduler scheduler;
    // The frame deque the interpreter is currently operating on. Routes to
    // the running thread's frames. A reference so existing code that writes
    // `m_call_stack.push_back(...)` translates to `call_stack().push_back(...)`.
    std::deque<Frame>& call_stack() { return scheduler.current()->frames; }

    // Called by the Thread.start() native. Spawns the thread into the
    // scheduler's ready queue; it runs when the current thread next yields.
    JavaThread* start_thread(ObjRef thread_ref, ObjRef runnable,
                             MethodDef* run_method, ClassDef* run_klass) {
        return scheduler.spawn(thread_ref, [this, runnable, run_method, run_klass]() {
            invoke(run_method, run_klass,
                   std::vector<Slot>{Slot::from_ref(runnable)});
        });
    }

    // The ObjRef of the java.lang.Thread currently executing.
    ObjRef current_thread_ref() const {
        return scheduler.current() ? scheduler.current()->java_ref : NULL_REF;
    }

    // Back-compat: some code paths (Thread.currentThread native, the old
    // thread-error logger) used to read VM::current_thread directly. Keep
    // the field name as a read-only alias populated on each schedule.
    ObjRef current_thread = NULL_REF;

private:
    // ── Internal execution ────────────────────────────────────────────────────
    void exec_frame(Frame& frame);

    // Wires the always-on root sources into m_heap. Called from each
    // constructor.
    void register_default_roots();
};
