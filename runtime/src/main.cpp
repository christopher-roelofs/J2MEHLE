#include <csignal>
#include <iostream>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>
#include "util/jar.hpp"
#include "util/game_config.hpp"
#include "vm/vm.hpp"
#include "util/vclock.hpp"
#include "vm/stub_registry.hpp"
#include "midp/natives.hpp"
#include "backend/display.hpp"
#include <filesystem>
namespace fs = std::filesystem;

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#ifdef __ANDROID__
extern "C" int j2me_android_bootstrap(const char* version_tag,
                                      std::vector<std::string>& out_argv);
#endif

// Declared in interpreter.cpp — set true to trace every opcode
extern bool g_trace;

// Ahead-of-time hook. A statically recompiled game (bytecode translated to
// C++ and linked into this binary) overrides this weak symbol to install
// its generated method bodies as native_impl on the matching MethodDefs.
// The plain interpreter build leaves it as a no-op.
__attribute__((weak)) void j2me_aot_install(VM&) {}

// Defined in graphics_natives.cpp — override before register_graphics_natives
extern int g_screen_w, g_screen_h;

namespace {

// SIGINT (Ctrl+C) / SIGTERM handler. Does nothing beyond setting a flag and
// printing a short note — signal handlers must be async-signal-safe, and
// write(2) is, fprintf is not. Display::flush() polls the flag and returns
// false next frame, which throws QuitRequest and unwinds cleanly so RMS
// saves and other finalizers run. A second signal triggers immediate exit.
void on_quit_signal(int) {
    if (g_quit_requested) {
        static const char kMsg[] = "\n[j2me] second signal — forcing exit\n";
        (void)!write(2, kMsg, sizeof(kMsg) - 1);
        _exit(130);
    }
    g_quit_requested = 1;
    static const char kMsg[] = "\n[j2me] shutdown requested — unwinding\n";
    (void)!write(2, kMsg, sizeof(kMsg) - 1);
}

void install_signal_handlers() {
    struct sigaction sa{};
    sa.sa_handler = on_quit_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // no SA_RESTART — we want blocking syscalls to wake
    sigaction(SIGINT,  &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
}

void print_usage(const char* argv0) {
    std::cerr <<
        "usage: " << argv0 << " <file.jar> [MIDletClass] [WxH] [options]\n"
        "\n"
        "MIDletClass is read from the JAR's META-INF/MANIFEST.MF\n"
        "(MIDlet-1 attribute) when omitted. WxH may also be passed via\n"
        "--resolution.\n"
        "\n"
        "Display:\n"
        "  --resolution WxH     Override screen resolution (e.g. 240x320).\n"
        "                       Wins over config.json. Same effect as the\n"
        "                       positional [WxH] form, just clearer.\n"
        "  --landscape          Wide window: game centred at full height with\n"
        "                       a background behind it; keypad overlay off.\n"
        "  --background PATH    Image behind the game in --landscape mode\n"
        "                       (default: ambient stretch of the game frame).\n"
        "  --auto-res           Try to detect target screen resolution from\n"
        "                       manifest hints + PNG-mode dimensions. Off by\n"
        "                       default — heuristic, sometimes wrong; pass\n"
        "                       an explicit --resolution for guaranteed-correct\n"
        "                       sizing.\n"
        "\n"
        "Automation / headless:\n"
        "  --headless           No SDL window. Games render to an offscreen\n"
        "                       surface; no user input is polled.\n"
        "  --ticks N            Max flush() calls before forcing quit.\n"
        "  --tick-ms M          Delay (ms) per flush in headless (default 0).\n"
        "  --run-ms N           Wall-clock cap (ms) from first flush.\n"
        "  --ppm PATH           Write framebuffer as P6 on exit.\n"
        "  --keys LIST          Comma-separated scripted keys. Names:\n"
        "                       UP DOWN LEFT RIGHT FIRE SELECT SOFT1 SOFT2\n"
        "                       STAR POUND  0..9  (digit names = digit key)\n"
        "                       Each key gets a press/release pair spaced\n"
        "                       J2ME_KEY_INTERVAL ticks apart (default 15)\n"
        "                       and held J2ME_KEY_HOLD ticks (default 3).\n"
        "  --quiet              Silence startup banner.\n"
        "  --bios PATH          Optional classes.jar with MIDP/CLDC framework\n"
        "                       impls (e.g. compiled phoneME sources). Game\n"
        "                       jar shadows BIOS on name collision.\n";
}

// Read META-INF/MANIFEST.MF and pull the MIDlet-1 third comma-separated
// field — the main class. MIDP-2.0 format:
//     MIDlet-1: <display name>, <icon path>, <main class>
// Returns empty string when the manifest is missing or doesn't have the
// attribute.
std::string detect_midlet_class(const JarFile& jar) {
    if (!jar.has("META-INF/MANIFEST.MF")) return {};
    const auto& bytes = jar.get("META-INF/MANIFEST.MF");
    std::string text(bytes.begin(), bytes.end());

    // Walk lines, find one starting (case-insensitive) with "MIDlet-1:".
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        std::string line = text.substr(pos, eol - pos);
        // Strip trailing CR
        if (!line.empty() && line.back() == '\r') line.pop_back();
        // Case-insensitive prefix check
        const std::string key = "MIDlet-1:";
        if (line.size() >= key.size()) {
            bool match = true;
            for (size_t i = 0; i < key.size(); ++i) {
                char a = line[i], b = key[i];
                if (a >= 'A' && a <= 'Z') a += 32;
                if (b >= 'A' && b <= 'Z') b += 32;
                if (a != b) { match = false; break; }
            }
            if (match) {
                std::string val = line.substr(key.size());
                // Trim leading whitespace
                size_t s = val.find_first_not_of(" \t");
                if (s != std::string::npos) val.erase(0, s);
                // Split on ',' — third field is the class.
                std::vector<std::string> parts;
                size_t p = 0;
                while (p <= val.size()) {
                    size_t c = val.find(',', p);
                    if (c == std::string::npos) c = val.size();
                    std::string tok = val.substr(p, c - p);
                    // Trim
                    size_t l = tok.find_first_not_of(" \t");
                    size_t r = tok.find_last_not_of(" \t");
                    tok = (l == std::string::npos) ? "" : tok.substr(l, r - l + 1);
                    parts.push_back(tok);
                    p = c + 1;
                }
                if (parts.size() >= 3) return parts[2];
                return {};
            }
        }
        pos = eol + 1;
    }
    return {};
}

// True if `s` looks like a "WxH" resolution token (e.g. "240x320").
bool looks_like_resolution(const std::string& s) {
    int w = 0, h = 0;
    int n = std::sscanf(s.c_str(), "%dx%d", &w, &h);
    return n == 2 && w > 0 && h > 0;
}

int avk_from_name(const std::string& s) {
    // Digits — numeric name maps to MIDP ASCII code.
    if (s.size() == 1 && s[0] >= '0' && s[0] <= '9') return (int)s[0];
    if (s == "UP")     return -1;
    if (s == "DOWN")   return -2;
    if (s == "LEFT")   return -3;
    if (s == "RIGHT")  return -4;
    if (s == "FIRE" || s == "SELECT" || s == "OK") return -5;
    if (s == "SOFT1" || s == "LSOFT" || s == "LEFTSOFT")  return -6;
    if (s == "SOFT2" || s == "RSOFT" || s == "RIGHTSOFT") return -7;
    if (s == "STAR")   return 42;   // '*'
    if (s == "POUND" || s == "HASH") return 35;  // '#'
    return 0;
}

std::vector<ScriptedKey> build_key_script(const std::string& list) {
    std::vector<ScriptedKey> out;
    int interval = 15, hold = 3;
    if (const char* e = std::getenv("J2ME_KEY_INTERVAL")) interval = std::max(1, std::atoi(e));
    if (const char* e = std::getenv("J2ME_KEY_HOLD"))     hold     = std::max(1, std::atoi(e));
    size_t start = 0;
    int idx = 0;
    while (start <= list.size()) {
        size_t c = list.find(',', start);
        if (c == std::string::npos) c = list.size();
        if (c > start) {
            std::string tok = list.substr(start, c - start);
            while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t')) tok.erase(tok.begin());
            while (!tok.empty() && (tok.back()  == ' ' || tok.back()  == '\t')) tok.pop_back();
            int code = avk_from_name(tok);
            if (code) {
                out.push_back({code, idx * interval, hold});
                ++idx;
            }
        }
        start = c + 1;
    }
    return out;
}

} // namespace

int main(int argc, char* argv[]) {
    extern void j2me_set_instrumentation();
    g_trace = (std::getenv("J2ME_TRACE") != nullptr);
    j2me_set_instrumentation();
    if (const char* vc = std::getenv("J2ME_VCLOCK"); vc && *vc == '1') {
        vclock::enabled = true;
        std::cerr << "[vclock] deterministic virtual clock enabled\n";
    }
    extern uint64_t g_heartbeat_insns;
    if (const char* e = std::getenv("J2ME_HEARTBEAT")) {
        g_heartbeat_insns = (uint64_t)std::strtoull(e, nullptr, 10);
        j2me_set_instrumentation();
    }
    install_signal_handlers();

#ifdef __EMSCRIPTEN__
    // Browser entry: hardcode the POC invocation. The JAR and resolution come
    // from CMake cache variables baked into the build (J2ME_WEB_MIDLET,
    // J2ME_WEB_RES). Everything is preloaded into MEMFS via --preload-file.
    // Ignore whatever argv the JS glue synthesized.
    static const char* kArgv[] = {
        "j2me",
        "/game.jar",
        J2ME_WEB_MIDLET,
        J2ME_WEB_RES,
        nullptr,
    };
    argc = 4;
    argv = const_cast<char**>(kArgv);
#endif

#ifdef __ANDROID__
    // SDLActivity hands us a synthetic argv — discard it and synthesize
    // our own from assets/args.cfg after extracting bundled files into
    // internal storage. `version_tag` gates re-extraction; bump it when
    // bundled assets change (e.g. new keypad layout shipped).
    static std::vector<std::string> kAndroidArgs;
    static std::vector<const char*> kAndroidArgv;
    int n = j2me_android_bootstrap("v8-default-layout", kAndroidArgs);
    if (n <= 0) {
        std::cerr << "[android] bootstrap failed\n";
        return 1;
    }
    kAndroidArgv.clear();
    for (auto& s : kAndroidArgs) kAndroidArgv.push_back(s.c_str());
    kAndroidArgv.push_back(nullptr);
    argc = n;
    argv = const_cast<char**>(kAndroidArgv.data());
#endif

    // Split args into positional (jar, class, WxH) and option flags. Keeps
    // the existing `j2me <jar> <class> [WxH]` invocation working, while
    // `--foo` options can appear anywhere after the required two positionals.
    std::vector<const char*> pos;
    bool     headless = false;
    bool     quiet    = false;
    uint64_t max_ticks = 0;
    uint64_t max_run_ms = 0;
    uint32_t tick_ms = 0;
    std::string ppm_path;
    std::string keys_arg;
    std::string bios_path;
    std::string resolution_flag;  // from --resolution; supersedes positional WxH
    bool        landscape_flag = false;
    std::string background_flag;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::cerr << name << " requires an argument\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if      (a == "--headless") headless = true;
        else if (a == "--quiet")    quiet = true;
        else if (a == "--ticks")    max_ticks  = (uint64_t)std::strtoull(need("--ticks"),  nullptr, 10);
        else if (a == "--run-ms")   max_run_ms = (uint64_t)std::strtoull(need("--run-ms"), nullptr, 10);
        else if (a == "--tick-ms")  tick_ms    = (uint32_t)std::strtoul (need("--tick-ms"), nullptr, 10);
        else if (a == "--ppm")      ppm_path   = need("--ppm");
        else if (a == "--keys")     keys_arg   = need("--keys");
        else if (a == "--bios")     bios_path  = need("--bios");
        else if (a == "--resolution" || a == "--res") resolution_flag = need(a.c_str());
        else if (a == "--auto-res") { extern bool g_auto_res; g_auto_res = true; }
        else if (a == "--landscape") landscape_flag = true;
        else if (a == "--background") background_flag = need("--background");
        else if (a == "--help" || a == "-h") { print_usage(argv[0]); return 0; }
        else if (!a.empty() && a[0] == '-') {
            std::cerr << "unknown option: " << a << "\n";
            print_usage(argv[0]);
            return 2;
        }
        else pos.push_back(argv[i]);
    }

    if (pos.empty()) {
        print_usage(argv[0]);
        return 1;
    }

    // Disambiguate positionals after the JAR. The pre-existing CLI was
    // `<jar> <class> [WxH]`; we now allow class to be omitted (read from
    // manifest) and WxH to be passed via --resolution. Recognised forms:
    //   <jar>
    //   <jar> <class>
    //   <jar> <WxH>
    //   <jar> <class> <WxH>
    //   <jar> <WxH> <class>      (order-tolerant)
    // Anything matching `\d+x\d+` is treated as a resolution; the other
    // positional (if present) is the MIDlet class.
    const char* explicit_class = nullptr;
    const char* positional_wh  = nullptr;
    for (size_t i = 1; i < pos.size(); ++i) {
        if (looks_like_resolution(pos[i])) {
            if (!positional_wh) positional_wh = pos[i];
        } else {
            if (!explicit_class) explicit_class = pos[i];
        }
    }

    // Per-game config: ~/.j2me/<jar-stem>/config.json. Values here are
    // applied first; any CLI argument that follows overrides them. First
    // run writes a defaults file so users have something to edit.
    std::string jar_stem = fs::path(pos[0]).stem().string();
    GameConfig cfg = GameConfig::load(jar_stem);
    extern bool g_screen_explicit;
    if (auto wh = cfg.parsed_resolution()) {
        g_screen_w = wh->first;
        g_screen_h = wh->second;
        g_screen_explicit = true;
        if (!quiet)
            std::cerr << "[config] resolution from config.json: "
                      << g_screen_w << "x" << g_screen_h << "\n";
    }
    // Keypad prefs are deferred: Overlay::configure() picks them up when
    // Display::open() fires on the first paint.
    fprintf(stderr,
            "[config] loaded for stem=%s: resolution=%s keypad_layout=%s "
            "keypad_visible=%d transparent_color_key=0x%x\n",
            jar_stem.c_str(), cfg.resolution.c_str(),
            cfg.keypad_layout.c_str(), cfg.keypad_visible ? 1 : 0,
            cfg.transparent_color_key);
    Display::instance().overlay().prefer_layout_by_name(cfg.keypad_layout);
    Display::instance().overlay().prefer_visible(cfg.keypad_visible);
    // Landscape presentation: CLI wins over config.json. A relative
    // background path resolves against the config's own directory.
    {
        bool landscape = landscape_flag || cfg.landscape;
        std::string bg = !background_flag.empty() ? background_flag : cfg.background;
        if (!bg.empty() && !fs::path(bg).is_absolute()) {
            std::string cfg_path = GameConfig::path_for(jar_stem);
            if (!cfg_path.empty())
                bg = (fs::path(cfg_path).parent_path() / bg).string();
        }
        Display::instance().set_landscape(landscape);
        Display::instance().set_background_path(bg);
        if (landscape && !quiet)
            std::cerr << "[display] landscape mode"
                      << (bg.empty() ? " (ambient background)" : ", background " + bg) << "\n";
    }
    // Per-game transparent-colour-key override read by graphics_natives's
    // PNG fallback (load_png_arg). Default 0xFF00FF (magic pink). -1 = off.
    extern int g_transparent_color_key;
    g_transparent_color_key = cfg.transparent_color_key;
    // Per-game phone profile — drives microedition.platform (natives.cpp)
    // and the SDL→MIDP key-code map (display.cpp).
    extern std::string g_phone_type;
    g_phone_type = cfg.phone_type.empty() ? "default" : cfg.phone_type;
    // Per-game softkey swap (Anno 1503's reversed -6/-7 expectation).
    extern bool g_softkeys_swap;
    g_softkeys_swap = cfg.softkey_swap;

    // Optional resolution override. --resolution flag wins over a
    // positional WxH; either wins over config.json.
    {
        const char* wh = !resolution_flag.empty() ? resolution_flag.c_str()
                                                  : positional_wh;
        if (wh) {
            int w = 0, h = 0;
            if (std::sscanf(wh, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
                g_screen_w = w;
                g_screen_h = h;
                g_screen_explicit = true;
            }
        }
    }

    // Configure the display before the MIDlet runs. open() is lazy (first
    // paint), so these settings are applied when it fires.
    if (headless) {
        Display::instance().set_headless(true);
        Display::instance().set_max_ticks(max_ticks);
        Display::instance().set_max_run_ms(max_run_ms);
        Display::instance().set_tick_ms(tick_ms);
    }
    // Scripted keys work in both headless and windowed runs.
    if (!keys_arg.empty())
        Display::instance().set_key_script(build_key_script(keys_arg));

    auto dump_ppm = [&]() {
        if (ppm_path.empty()) return;
        if (Display::instance().save_ppm(ppm_path)) {
            if (!quiet)
                std::cerr << "[j2me] wrote " << ppm_path << "\n";
        } else {
            std::cerr << "[j2me] failed to write " << ppm_path << "\n";
        }
    };

    try {
        JarFile jar(pos[0]);

        // Resolve the MIDlet class. Explicit positional wins; otherwise
        // pull MIDlet-1 from META-INF/MANIFEST.MF.
        std::string midlet_class = explicit_class ? explicit_class
                                                  : detect_midlet_class(jar);
        if (midlet_class.empty()) {
            std::cerr << "could not determine MIDlet class — pass it explicitly\n"
                         "(no MIDlet-1 attribute in " << pos[0]
                      << "'s manifest)\n";
            return 1;
        }
        if (!explicit_class && !quiet)
            std::cerr << "[manifest] MIDlet class: " << midlet_class << "\n";

        std::unique_ptr<VM> vm_up;
        if (bios_path.empty()) {
            vm_up = std::make_unique<VM>(pos[0]);
        } else {
            if (!quiet) std::cout << "[bios] " << bios_path << "\n";
            vm_up = std::make_unique<VM>(pos[0], bios_path);
        }
        VM& vm = *vm_up;

        register_natives(vm, jar);
        j2me_aot_install(vm);
        register_graphics_natives(vm, jar);
        register_m3g_natives(vm, jar);
        register_lcdui_natives(vm);

        // ── GC tuning via env vars ───────────────────────────────────────────
        // J2ME_GC=0                 → disable GC entirely (emergency fallback)
        // J2ME_GC_THRESHOLD=<MB>    → force a smaller threshold for test runs
        // The default threshold is set by the VM constructor (32 MB game,
        // 64 MB with BIOS). Most short MIDlets stay well under either.
        const bool gc_trace = []() {
            const char* t = std::getenv("J2ME_GC_TRACE");
            return t && *t == '1';
        }();
        if (const char* off = std::getenv("J2ME_GC"); off && std::string(off) == "0") {
            vm.heap().disable_gc();
            if (gc_trace) std::fprintf(stderr, "[gc] disabled (J2ME_GC=0)\n");
        }
        if (const char* th = std::getenv("J2ME_GC_THRESHOLD")) {
            size_t mb = (size_t)std::atoll(th);
            if (mb > 0) {
                vm.heap().set_gc_threshold(mb * 1024ull * 1024ull);
                if (gc_trace) std::fprintf(stderr, "[gc] threshold = %zu MB\n", mb);
            }
        }
        // Test hook: force a GC every N allocations regardless of threshold.
        // Used to exercise root coverage on small-heap workloads.
        if (const char* fe = std::getenv("J2ME_GC_FORCE_EVERY")) {
            uint32_t n = (uint32_t)std::atoll(fe);
            if (n > 0) {
                vm.heap().force_gc_every(n);
                if (gc_trace)
                    std::fprintf(stderr, "[gc] forcing collection every %u allocs\n", n);
            }
        }

        // Some titles (e.g. Jamdat framework games) draw via direct Graphics
        // calls and never invoke Canvas.repaint()/GameCanvas.flushGraphics().
        // Display::open() is normally lazy; force it in headless mode when a
        // PPM is requested so save_ppm has a surface to serialize even if the
        // game never goes through a paint path that opens it itself.
        if (headless && !ppm_path.empty())
            Display::instance().open(g_screen_w, g_screen_h);

        // Workaround for VServ ad SDK: if the JAR ships VservManager (used by
        // 365 Puzzle Club, 3D Bomberman, etc.), override its <clinit> to set
        // startMainApp=true. Without this, the MIDlet creates a VservManager,
        // which spins up an ad-fetch thread that hangs (no network, slow
        // timeouts). With startMainApp=true, the MIDlet skips ad fetch and
        // goes directly into the game.
        // VServ ad-SDK bypass: override the constructor so that creating a
        // VservManager just sets startMainApp=true and immediately calls
        // MIDlet.startMainApp() / startApp() to launch the game. Without this
        // the VServ thread tries to fetch ad data from the network and hangs.
        if (jar.has("VservManager.class")) {
            vm.register_native("VservManager", "<init>",
                "(Ljavax/microedition/midlet/MIDlet;Ljava/util/Hashtable;)V",
                [](VM& v2, Frame&, std::span<Slot> args) {
                    ObjRef midlet = args[1].as_ref();
                    // Only bypass the FIRST VServ instance (initial game
                    // launch). Mid-game ads re-create VservManager — those
                    // become no-ops (constructor doesn't reinitialize).
                    static bool bypassed_once = false;
                    if (bypassed_once) return;
                    bypassed_once = true;
                    v2.set_static("VservManager", "startMainApp", "Z",
                                  Slot::from_int(1));
                    HeapObject* mobj = v2.heap().deref(midlet);
                    if (!mobj || !mobj->klass) return;
                    // Run the BoxAL game's main-app constructor first (creates
                    // game canvas and other state), then call startMainApp.
                    auto invoke_if = [&](const char* name) {
                        MethodDef* m = mobj->klass->resolve_virtual(name, "()V");
                        if (!m) return;
                        try {
                            v2.invoke(m, mobj->klass, {Slot::from_ref(midlet)});
                        } catch (const QuitRequest&) { throw; }
                        catch (...) {}
                    };
                    invoke_if("constructorMainApp");
                    invoke_if("startMainApp");
                });
            vm.register_noop("VservManager", "showAtStart", "()V",
                "ad-network hook; we never display ads",
                [](VM&, Frame&, std::span<Slot>) {});
            vm.register_noop("VservManager", "showAtEnd", "()V",
                "ad-network hook; we never display ads",
                [](VM&, Frame&, std::span<Slot>) {});
            vm.register_noop("VservManager", "show", "()V",
                "ad-network hook; we never display ads",
                [](VM&, Frame&, std::span<Slot>) {});
            // 365 Puzzle Club's VservManager kicks off a Runnable background
            // thread from Canvas.showNotify() that dereferences the internal
            // Hashtable/Thread fields our <init> bypass never populated (it
            // replaces the constructor body whole). NPE at VservManager.a@13
            // is that thread pulling `notify-once` out of a null config map.
            // Turning run() into a no-op kills the ad-fetch Runnable body;
            // the `a(…)` overloads below cover every helper the background
            // code path might still reach through other entry points (paint,
            // keyPressed, Timer callbacks etc.).
            // register_native (not register_noop) because VservManager ships
            // bytecode for all of these — FillGap binding would be ignored.
            // register_native flips the NATIVE access flag on the existing
            // method so dispatch lands on our empty lambda.
            //
            // VservManager has a dozen+ obfuscated helpers named a/b/c/etc.
            // The ad-fetch thread (365 Puzzle) walks through several of them,
            // so rather than enumerate every signature we iterate the loaded
            // ClassDef and no-op every method whose name is a single letter
            // other than constructors and the public entrypoints we want to
            // keep reachable (showAtStart/show/showAtEnd handled separately).
            if (ClassDef* vsm = vm.loader().find("VservManager")) {
                for (MethodDef& md : vsm->methods) {
                    if (md.name == "<init>" || md.name == "<clinit>") continue;
                    if (md.name == "showAtStart" || md.name == "showAtEnd" ||
                        md.name == "show" || md.name == "paint" ||
                        md.name == "hideNotify" || md.name == "showNotify") continue;
                    if (md.name.size() != 1 && md.name != "run") continue;
                    // Push a zero/null of the right type so non-void helpers
                    // (e.g. VservManager.a(String)String) keep the caller's
                    // stack balanced.
                    auto ret = md.ret_type;
                    vm.register_native("VservManager", md.name, md.descriptor,
                        [ret](VM&, Frame& f, std::span<Slot>) {
                            switch (ret) {
                                case MethodDef::RetType::Int:    f.push_int(0);       break;
                                case MethodDef::RetType::Long:   f.push_long(0);      break;
                                case MethodDef::RetType::Float:  f.push_float(0.0f);  break;
                                case MethodDef::RetType::Double: f.push_double(0.0);  break;
                                case MethodDef::RetType::Ref:    f.push_ref(NULL_REF);break;
                                default: break;  // Void
                            }
                        });
                }
            }
        }

        if (!quiet) std::cout << "Starting MIDlet: " << midlet_class << "\n";
        vm.run(midlet_class);
        if (!quiet) std::cout << "MIDlet exited cleanly.\n";

    } catch (const QuitRequest&) {
        if (!quiet) std::cout << "User closed the window.\n";
    } catch (const JvmException& e) {
        std::cerr << "JVM exception: " << e.message;
        if (!e.location.empty()) std::cerr << " at " << e.location;
        std::cerr << "\n";
        dump_ppm();
        dump_stub_report();
        return 1;
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        dump_ppm();
        dump_stub_report();
        return 1;
    }

    dump_ppm();
    dump_stub_report();
    return 0;
}
