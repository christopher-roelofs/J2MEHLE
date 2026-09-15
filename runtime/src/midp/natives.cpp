#include "util/vclock.hpp"
#include "natives.hpp"
#include "vm/vm.hpp"
#include "vm/heap.hpp"
#include "util/jar.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <thread>
#include <unordered_map>

#include <SDL.h>
#include <SDL_mixer.h>
#include <SDL_ttf.h>
#include "backend/display.hpp"
#include "midp/audio_eas.hpp"

namespace fs = std::filesystem;

// Defined in graphics_natives.cpp
extern int g_screen_w, g_screen_h;
TTF_Font* get_ttf_font(int px_size, bool bold, bool mono = false);  // defined in graphics_natives.cpp

// ── Sonivox EAS music hook (file scope so it can be a C callback) ───────────
// SDL_mixer's bundled Timidity ignores `soundfont` directives and only plays
// from old-style .pat patches, so MIDI through Mix_LoadMUS_RW is silent on
// stock builds (Android, anywhere without system patches). We route MIDI
// through Sonivox EAS — already linked into the binary — and feed its PCM
// into SDL_mixer's music slot via Mix_HookMusic. WAV/MP3/OGG still go through
// Mix_LoadMUS_RW / Mix_LoadWAV_RW unchanged.
namespace {

struct EasMusicState {
    std::vector<uint8_t> bytes;          // copy kept alive for re-open on loop
    std::unique_ptr<eas::Stream> stream;
    SDL_AudioStream* resampler = nullptr; // EAS rate → mixer rate
    int loops_remaining = 0;             // -1 = forever
    bool eos = false;
};

std::unique_ptr<EasMusicState> g_eas_music;
int g_eas_mixer_rate = 48000;
int g_eas_mixer_channels = 2;

// Set by Player.start() when an EAS-backed (MIDI) clip starts; the audio
// thread stores it back into g_eas_eom_pending the moment playback finishes
// naturally (loops_remaining hits 0 and render returns 0). The main thread
// drains the pending ref via drain_pending_player_events() and invokes
// PlayerListener.playerUpdate(player, "endOfMedia", null). Without this,
// games that chain music on the END_OF_MEDIA callback (Harry Potter 3
// per J2ME-Loader commit 12a05b7) hang after the first track.
ObjRef                 g_eas_active_player = NULL_REF;
std::atomic<ObjRef>    g_eas_eom_pending{NULL_REF};

// File-scope so the audio-EOM drain helper outside register_natives can read
// it. addPlayerListener / removePlayerListener mutate this from Java threads;
// drain_pending_player_events reads it from a Java thread too. The audio
// thread never touches the listener map — it only flips g_eas_eom_pending.
std::unordered_map<ObjRef, ObjRef> g_player_listeners;

// Same shape for Nokia Sound. Sound.setSoundListener stores the listener;
// drain dispatches SoundListener.soundStateChanged(sound, SOUND_STOPPED=1)
// when EAS finishes a non-looping clip. g_eas_active_player carries either
// kind of ref; drain looks up both maps and fires whichever matches.
std::unordered_map<ObjRef, ObjRef> g_nokia_sound_listeners;

void eas_music_hook(void* /*udata*/, Uint8* out, int out_len) {
    std::memset(out, 0, out_len);
    EasMusicState* st = g_eas_music.get();
    if (!st || !st->stream || !st->resampler || st->eos) return;

    const int eas_chans = eas::channels();
    int got = 0;
    while (got < out_len) {
        int avail = SDL_AudioStreamAvailable(st->resampler);
        if (avail > 0) {
            int n = SDL_AudioStreamGet(st->resampler, out + got, out_len - got);
            if (n > 0) { got += n; continue; }
            if (n < 0) return;
        }
        int16_t tmp[2048];
        int eas_frames = (int)(sizeof(tmp) / sizeof(int16_t) / eas_chans);
        int rendered = st->stream->render(tmp, eas_frames);
        if (rendered <= 0) {
            if (st->loops_remaining != 0) {
                if (st->loops_remaining > 0) --st->loops_remaining;
                auto fresh = std::make_unique<eas::Stream>();
                if (!fresh->open(st->bytes.data(), st->bytes.size())) {
                    st->eos = true;
                    SDL_AudioStreamFlush(st->resampler);
                    return;
                }
                st->stream = std::move(fresh);
                continue;
            }
            st->eos = true;
            // Notify the main thread to dispatch
            // PlayerListener.playerUpdate(p, "endOfMedia", null). Audio
            // thread can't call into the interpreter directly; the main
            // thread drains this flag from Thread.yield()'s native.
            if (g_eas_active_player != NULL_REF)
                g_eas_eom_pending.store(g_eas_active_player,
                                        std::memory_order_release);
            SDL_AudioStreamFlush(st->resampler);
            if (SDL_AudioStreamAvailable(st->resampler) > 0) continue;
            return;
        }
        SDL_AudioStreamPut(st->resampler, tmp,
                           rendered * eas_chans * (int)sizeof(int16_t));
    }

    // Mix_HookMusic bypasses Mix_VolumeMusic — apply it ourselves so the MMAPI
    // VolumeControl natives keep behaving like the SDL_mixer path.
    int vol = Mix_VolumeMusic(-1);
    if (vol < MIX_MAX_VOLUME) {
        int16_t* s = reinterpret_cast<int16_t*>(out);
        int n = out_len / (int)sizeof(int16_t);
        for (int i = 0; i < n; ++i) s[i] = (int16_t)((int)s[i] * vol / MIX_MAX_VOLUME);
    }
}

void eas_music_stop() {
    if (!g_eas_music) return;
    Mix_HookMusic(nullptr, nullptr);
    if (g_eas_music->resampler) SDL_FreeAudioStream(g_eas_music->resampler);
    g_eas_music.reset();
    // Stop is an explicit close — the listener should NOT see endOfMedia.
    // Clear both the active player and any racing pending notification.
    g_eas_active_player = NULL_REF;
    g_eas_eom_pending.store(NULL_REF, std::memory_order_release);
}

bool eas_music_start(const std::vector<uint8_t>& bytes, int loops) {
    if (!eas::init()) return false;
    eas_music_stop();
    auto st = std::make_unique<EasMusicState>();
    st->bytes = bytes;
    st->stream = std::make_unique<eas::Stream>();
    if (!st->stream->open(st->bytes.data(), st->bytes.size())) {
        fprintf(stderr, "[audio] EAS open failed\n");
        return false;
    }
    st->resampler = SDL_NewAudioStream(
        AUDIO_S16SYS, (Uint8)eas::channels(),       eas::sample_rate(),
        AUDIO_S16SYS, (Uint8)g_eas_mixer_channels,  g_eas_mixer_rate);
    if (!st->resampler) {
        fprintf(stderr, "[audio] SDL_NewAudioStream failed: %s\n", SDL_GetError());
        return false;
    }
    st->loops_remaining = loops;  // -1 = forever, otherwise extra loops
    g_eas_music = std::move(st);
    Mix_HaltMusic();              // clear any prior Mix_PlayMusic state
    Mix_HookMusic(eas_music_hook, nullptr);
    return true;
}

// Display.callSerially queue. Drained once per bootstrap event-pump tick
// from drain_callserially_queue (called by VM::run). Runnables enqueued
// while a batch is draining run on the next tick — that gives the natural
// "one frame per callSerially" cadence MIDP games expect.
std::vector<ObjRef> g_callserially_queue;

}  // namespace

// Drain the Display.callSerially queue. Each Runnable's run() is invoked
// synchronously; runnables enqueued during the drain are deferred to the
// next call. Bejeweled Twist's main game loop is structured as
//   run() { tick(); repaint(); display.callSerially(this); }
// so this is the heartbeat that keeps the game advancing.
void drain_callserially_queue(VM& v) {
    if (g_callserially_queue.empty()) return;
    std::vector<ObjRef> batch;
    batch.swap(g_callserially_queue);
    for (ObjRef r : batch) {
        HeapObject* obj = v.heap().deref(r);
        if (!obj || !obj->klass) continue;
        MethodDef* run = obj->klass->resolve_virtual("run", "()V");
        if (!run) continue;
        try {
            v.invoke(run, obj->klass, std::vector<Slot>{Slot::from_ref(r)});
        } catch (const JvmException&) {
            // Runnable threw: swallow so a misbehaving listener doesn't
            // kill the rest of the queue. Real MIDP would propagate to the
            // event thread's uncaught handler; we don't have one.
        }
    }
}

// Drain a pending EAS end-of-media notification and dispatch:
//   - PlayerListener.playerUpdate(player, "endOfMedia", null) for MMAPI Player
//   - SoundListener.soundStateChanged(sound, SOUND_STOPPED=1) for Nokia Sound
// Call from Java-thread context (e.g. Thread.yield's native). The audio
// thread can't safely call into the interpreter, so it just flips the
// atomic and the next yield drains it.
//
// Set J2ME_DISABLE_EOM=1 to skip dispatch entirely — useful when a game's
// listener callback re-enters Player methods reentrantly from inside the
// yield and deadlocks (Spore Origins on Android, post-music-end + collision
// sound). Default: dispatch enabled.
void drain_pending_player_events(VM& v) {
    // Default: skip dispatch — Spore Origins (Android) deadlocks when the
    // listener callback re-enters Player methods from inside a yield. Enable
    // with J2ME_ENABLE_EOM=1 only for games that genuinely chain music via
    // EOM (Harry Potter 3 per J2ME-Loader 12a05b7). The audio queue is
    // still drained so stale refs don't accumulate.
    if (!std::getenv("J2ME_ENABLE_EOM")) {
        g_eas_eom_pending.store(NULL_REF, std::memory_order_release);
        return;
    }
    ObjRef ref = g_eas_eom_pending.exchange(NULL_REF, std::memory_order_acq_rel);
    if (ref == NULL_REF) return;
    // MMAPI Player path
    if (auto it = g_player_listeners.find(ref); it != g_player_listeners.end()
        && it->second != NULL_REF) {
        ObjRef listener = it->second;
        HeapObject* lobj = v.heap().deref(listener);
        if (lobj && lobj->klass) {
            MethodDef* update = lobj->klass->resolve_virtual(
                "playerUpdate",
                "(Ljavax/microedition/media/Player;Ljava/lang/String;Ljava/lang/Object;)V");
            if (update) {
                ObjRef event = v.new_string("endOfMedia");
                try {
                    v.invoke(update, lobj->klass, std::vector<Slot>{
                        Slot::from_ref(listener),
                        Slot::from_ref(ref),
                        Slot::from_ref(event),
                        Slot::from_ref(NULL_REF),
                    });
                } catch (const QuitRequest&) { throw; }
                catch (...) {}
            }
        }
    }
    // Nokia Sound path
    if (auto it = g_nokia_sound_listeners.find(ref);
        it != g_nokia_sound_listeners.end() && it->second != NULL_REF) {
        ObjRef listener = it->second;
        HeapObject* lobj = v.heap().deref(listener);
        if (lobj && lobj->klass) {
            MethodDef* changed = lobj->klass->resolve_virtual(
                "soundStateChanged",
                "(Lcom/nokia/mid/sound/Sound;I)V");
            if (changed) {
                try {
                    v.invoke(changed, lobj->klass, std::vector<Slot>{
                        Slot::from_ref(listener),
                        Slot::from_ref(ref),
                        Slot::from_int(1 /* SOUND_STOPPED */),
                    });
                } catch (const QuitRequest&) { throw; }
                catch (...) {}
            }
        }
    }
}

// ─── UTF-8 ↔ character-index helpers ─────────────────────────────────────────
// Java strings are UTF-16 character-indexed.  We store UTF-8 internally, so we
// need to convert between byte offsets and character indices.

// Return the number of bytes consumed by the char starting at s[i], matching
// utf8_decode_at's tolerance for invalid sequences (single-byte fallback).
static inline size_t utf8_step(const std::string& s, size_t i) {
    if (i >= s.size()) return 1;
    uint8_t c = (uint8_t)s[i];
    if (c < 0x80) return 1;
    if (c < 0xC2) return 1;   // invalid start → Latin-1 fallback
    if (c < 0xE0) {
        return (i + 1 < s.size() && ((uint8_t)s[i+1] & 0xC0) == 0x80) ? 2 : 1;
    }
    if (c < 0xF0) {
        return (i + 2 < s.size()
                && ((uint8_t)s[i+1] & 0xC0) == 0x80
                && ((uint8_t)s[i+2] & 0xC0) == 0x80) ? 3 : 1;
    }
    return 4;
}

// Count the number of Unicode code points in a UTF-8 string.
static int32_t utf8_char_count(const std::string& s) {
    int32_t count = 0;
    for (size_t i = 0; i < s.size(); ) {
        i += utf8_step(s, i);
        ++count;
    }
    return count;
}

// Convert a character index to a byte offset.  Returns s.size() if idx >= char count.
static size_t utf8_char_to_byte(const std::string& s, int32_t char_idx) {
    size_t byte_off = 0;
    int32_t ci = 0;
    while (byte_off < s.size() && ci < char_idx) {
        byte_off += utf8_step(s, byte_off);
        ++ci;
    }
    return byte_off;
}

// Decode the Unicode code point at a byte offset.  Advances off past the character.
// Invalid UTF-8 sequences fall back to Latin-1 interpretation (1 byte = 1 char)
// so games that store single-byte chars in range 0x80-0xFF (e.g. via
// String.replace('~','\u0080')) don't get their following byte absorbed as a
// bogus UTF-8 continuation.
static uint16_t utf8_decode_at(const std::string& s, size_t& off) {
    if (off >= s.size()) return 0;
    uint8_t c = s[off];
    uint16_t cp;
    if (c < 0x80) {
        cp = c; off += 1;
    } else if (c < 0xC2) {
        // 0x80-0xBF are continuation bytes, 0xC0-0xC1 are overlong — none
        // are valid start bytes. Treat as Latin-1 fallback.
        cp = c; off += 1;
    } else if (c < 0xE0) {
        if (off + 1 < s.size() && ((uint8_t)s[off+1] & 0xC0) == 0x80) {
            cp = ((c & 0x1F) << 6) | (s[off+1] & 0x3F);
            off += 2;
        } else {
            cp = c; off += 1;  // invalid continuation → Latin-1 fallback
        }
    } else if (c < 0xF0) {
        if (off + 2 < s.size()
            && ((uint8_t)s[off+1] & 0xC0) == 0x80
            && ((uint8_t)s[off+2] & 0xC0) == 0x80) {
            cp = ((c & 0x0F) << 12) | ((s[off+1] & 0x3F) << 6) | (s[off+2] & 0x3F);
            off += 3;
        } else {
            cp = c; off += 1;
        }
    } else {
        // 4-byte chars → surrogate pair territory; return replacement char
        cp = 0xFFFD; off += 4;
    }
    return cp;
}

// Extract a character-indexed substring [from, to) as a UTF-8 std::string.
static std::string utf8_substring(const std::string& s, int32_t from, int32_t to) {
    size_t byte_from = utf8_char_to_byte(s, from);
    size_t byte_to   = utf8_char_to_byte(s, to);
    if (byte_from > s.size()) byte_from = s.size();
    if (byte_to   > s.size()) byte_to   = s.size();
    return s.substr(byte_from, byte_to - byte_from);
}

// ─── External storage for native-backed types ─────────────────────────────────
// Java standard library objects (String, StringBuffer, Hashtable, etc.) exist
// on the heap as empty shells (0-slot stubs).  Their actual data lives here,
// keyed by ObjRef.

struct AlertData {
    std::string title;
    std::string text;
    int32_t     timeout = -2;   // -2 = FOREVER per spec
    int32_t     type    = 0;
};
static std::unordered_map<ObjRef, AlertData> g_alerts;

static std::unordered_map<ObjRef, StreamEntry>   g_streams;
StreamEntry* find_stream(ObjRef ref) {
    auto it = g_streams.find(ref);
    return it == g_streams.end() ? nullptr : &it->second;
}
std::unordered_map<ObjRef, std::string>   g_string_buffers;
static std::unordered_map<ObjRef, int32_t>       g_integers;
// Hashtable: key ObjRef -> (map of key_hash -> pair<ObjRef,ObjRef>)
// For simplicity we use a vector of pairs and do linear search on equals.
using KVPair = std::pair<ObjRef, ObjRef>;
static std::unordered_map<ObjRef, std::vector<KVPair>> g_hashtables;
std::unordered_map<ObjRef, std::vector<ObjRef>> g_vectors;
static std::unordered_map<ClassDef*, ObjRef>           g_class_objects;
// Command listener storage (for all Displayables including List)
std::unordered_map<ObjRef, ObjRef> g_command_listeners;

// Shared with graphics_natives.cpp: every Command added via
// Displayable.addCommand, plus per-Command label/type/priority. The List
// renderer reads both to lay out its softbar (BACK→left, OK→right).
struct CommandInfo { ObjRef label = NULL_REF; int type = 0; int priority = 0; };
extern std::unordered_map<ObjRef, std::vector<ObjRef>> g_commands;
extern std::unordered_map<ObjRef, CommandInfo>         g_command_info;

// MIDP List UI: stores items for List Displayables. Each row holds both the
// original String ObjRef (so getString() returns the SAME ref the caller
// appended — Anno 1503's commandAction does `getString(i) == cmd.getLabel()`
// identity comparison) and a UTF-8 cache for the renderer.
struct ListItem { ObjRef ref = NULL_REF; std::string text; };
struct ListData {
    std::string title;
    int type = 0;  // IMPLICIT=3, EXCLUSIVE=1, MULTIPLE=2
    std::vector<ListItem> items;
    int selected = 0;
    ObjRef command_listener = NULL_REF;
    ObjRef select_command = NULL_REF;
};
static std::unordered_map<ObjRef, ListData> g_lists;

// RecordStore: ObjRef -> store name (lookup into g_record_stores)
static std::unordered_map<ObjRef, std::string>         g_recordstore_names;
static std::unordered_map<std::string, std::vector<std::vector<uint8_t>>> g_record_stores;
static std::string g_rms_dir;  // persistent storage directory

// ─── RecordStore persistence ─────────────────────────────────────────────────
// File format per store: [u32 num_records] then for each record:
//   [u32 length] [length bytes]    (length=0xFFFFFFFF means deleted/empty)

static fs::path rms_path(const std::string& store_name) {
    return fs::path(g_rms_dir) / (store_name + ".rms");
}

// Defensive read. If the file is truncated, has a garbage record count, or
// has a garbage record length, reject the whole load and clear the in-memory
// store so the game starts fresh — far safer than handing bogus state back
// to the MIDlet and watching it self-destruct. Saves from a crashed/killed
// previous run used to manifest as games stuck on boot animation.
static void rms_load(const std::string& store_name) {
    auto path = rms_path(store_name);
    if (!fs::exists(path)) return;
    std::ifstream in(path, std::ios::binary);
    if (!in) return;

    // Hard caps so a corrupt header can't ask us to allocate gigabytes.
    constexpr uint32_t kMaxRecords      = 1u << 20;   // 1M records
    constexpr uint32_t kMaxRecordBytes  = 16u << 20;  // 16 MB per record

    auto fail = [&](const char* why) {
        fprintf(stderr, "[rms] discarding corrupt %s (%s)\n",
                path.c_str(), why);
        g_record_stores[store_name].clear();
        // Leave the file on disk so the user can inspect — the game will
        // overwrite it on the next save via atomic rename.
    };

    uint32_t count = 0;
    if (!in.read(reinterpret_cast<char*>(&count), 4)) return fail("short header");
    if (count > kMaxRecords) return fail("implausible record count");

    auto& recs = g_record_stores[store_name];
    recs.clear();
    recs.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t len = 0;
        if (!in.read(reinterpret_cast<char*>(&len), 4))
            return fail("truncated in record header");
        if (len == 0xFFFFFFFFu) { recs[i].clear(); continue; }
        if (len > kMaxRecordBytes) return fail("implausible record length");
        recs[i].resize(len);
        if (len > 0 && !in.read(reinterpret_cast<char*>(recs[i].data()), len))
            return fail("truncated in record body");
    }
    fprintf(stderr, "[rms] loaded %s: %u records\n", store_name.c_str(), count);
}

// Atomic write: build the file as <name>.rms.tmp, flush+close, then rename
// over the real path. POSIX guarantees the rename is atomic on the same
// filesystem, so readers see either the old file or the new one — never a
// partially-written mix. Before this, Ctrl+C / ESC during a save could
// leave a truncated file that poisoned the next launch.
static void rms_save(const std::string& store_name) {
    if (g_rms_dir.empty()) return;
    fs::create_directories(g_rms_dir);
    auto path = rms_path(store_name);
    auto tmp  = path;
    tmp += ".tmp";

    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            fprintf(stderr, "[rms] failed to open %s\n", tmp.c_str());
            return;
        }
        auto& recs = g_record_stores[store_name];
        uint32_t count = (uint32_t)recs.size();
        out.write(reinterpret_cast<const char*>(&count), 4);
        for (auto& rec : recs) {
            if (rec.empty()) {
                uint32_t marker = 0xFFFFFFFFu;
                out.write(reinterpret_cast<const char*>(&marker), 4);
            } else {
                uint32_t len = (uint32_t)rec.size();
                out.write(reinterpret_cast<const char*>(&len), 4);
                out.write(reinterpret_cast<const char*>(rec.data()), len);
            }
        }
        out.flush();
        if (!out) {
            fprintf(stderr, "[rms] write failed on %s\n", tmp.c_str());
            fs::remove(tmp);
            return;
        }
    }  // ofstream destructor closes the file

    std::error_code ec;
    fs::rename(tmp, path, ec);
    if (ec) {
        fprintf(stderr, "[rms] rename %s -> %s failed: %s\n",
                tmp.c_str(), path.c_str(), ec.message().c_str());
        fs::remove(tmp, ec);
    }
}

// ─── Helper: class objects ────────────────────────────────────────────────────

static ObjRef get_class_object(VM& vm, ClassDef* klass) {
    auto it = g_class_objects.find(klass);
    if (it != g_class_objects.end()) return it->second;

    ClassDef* jlClass = vm.loader().find_or_stub("java/lang/Class");
    // Allocate a 2-slot object so we can store the ClassDef pointer split
    // across two int32_t fields.
    ObjRef ref = vm.heap().alloc_object(jlClass, 2);
    if (ref == NULL_REF) return NULL_REF;

    uintptr_t ptr = reinterpret_cast<uintptr_t>(klass);
    HeapObject* obj = vm.heap().deref(ref);
    obj->field(0).raw = static_cast<int32_t>(ptr & 0xFFFFFFFFu);
    obj->field(1).raw = static_cast<int32_t>((ptr >> 32) & 0xFFFFFFFFu);

    g_class_objects[klass] = ref;
    return ref;
}

static ClassDef* class_from_object(VM& vm, ObjRef ref) {
    if (ref == NULL_REF) return nullptr;
    HeapObject* obj = vm.heap().deref(ref);
    if (!obj) return nullptr;
    uint32_t lo = static_cast<uint32_t>(obj->field(0).raw);
    uint32_t hi = static_cast<uint32_t>(obj->field(1).raw);
    uintptr_t ptr = (static_cast<uintptr_t>(hi) << 32) | lo;
    return reinterpret_cast<ClassDef*>(ptr);
}

// ─── Helper: ensure class has at least N slots ────────────────────────────────
// Called before allocating objects of stub classes that we will access fields on.
static void ensure_slots(ClassDef* klass, uint32_t min_slots) {
    if (klass->instance_slot_count < min_slots)
        klass->instance_slot_count = min_slots;
}

// ─── Registration ─────────────────────────────────────────────────────────────

void register_natives(VM& vm, const JarFile& jar) {

    // Set up persistent RMS directory based on JAR name
    {
        fs::path jar_stem = fs::path(jar.path()).stem();
        const char* home = getenv("HOME");
        if (home)
            g_rms_dir = (fs::path(home) / ".j2me" / jar_stem.string() / "rms").string();
        fprintf(stderr, "[rms] storage dir: %s\n", g_rms_dir.c_str());
    }

    // java/lang/Class needs 2 slots to hold a ClassDef* pointer
    ensure_slots(vm.loader().find_or_stub("java/lang/Class"), 2);

    // Pre-initialize java.lang.System static fields so getstatic doesn't get null
    {
        ClassDef* ps_klass = vm.loader().find_or_stub("java/io/PrintStream");
        ObjRef stdout_ref  = vm.heap().alloc_object(ps_klass, 0);
        ObjRef stderr_ref  = vm.heap().alloc_object(ps_klass, 0);
        vm.set_static("java/lang/System", "out", "Ljava/io/PrintStream;",
                      Slot::from_ref(stdout_ref));
        vm.set_static("java/lang/System", "err", "Ljava/io/PrintStream;",
                      Slot::from_ref(stderr_ref));
    }

    // ── java.lang.Throwable ──────────────────────────────────────────────────
    // We don't have a real exception hierarchy; just make these no-ops so game
    // code can call e.printStackTrace() / e.getMessage() without crashing.
    vm.register_noop("java/lang/Throwable", "<init>", "()V",
        "no message field to init",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("java/lang/Throwable", "<init>", "(Ljava/lang/String;)V",
        "message arg discarded; getMessage() returns \"\"",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("java/lang/Throwable", "printStackTrace", "()V",
        "no stack-trace capture — deliberately silent",
        [](VM&, Frame&, std::span<Slot>) {});
    // BIOS Throwable.<init> calls these private native leaves; both are
    // spec-legal no-ops when there's no trace capture machinery.
    vm.register_noop("java/lang/Throwable", "fillInStackTrace", "()V",
        "no trace capture",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("java/lang/Throwable", "obtainBackTrace",
        "()Ljava/lang/Object;",
        "no trace capture; return null",
        [](VM&, Frame& f, std::span<Slot>) { f.push_ref(NULL_REF); });
    vm.register_native("java/lang/Throwable", "getMessage",      "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot>) { f.push_ref(v.new_string("")); });
    vm.register_native("java/lang/Throwable", "toString",        "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            ClassDef* k = v.heap().deref(args[0].as_ref()) ?
                          v.heap().deref(args[0].as_ref())->klass : nullptr;
            std::string name = k ? k->name : "java/lang/Throwable";
            std::replace(name.begin(), name.end(), '/', '.');
            f.push_ref(v.new_string(name));
        });
    vm.register_noop("java/lang/Exception", "<init>", "()V",
        "no message field to init",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("java/lang/Exception", "<init>", "(Ljava/lang/String;)V",
        "message arg discarded; getMessage() returns \"\"",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("java/lang/Exception", "printStackTrace", "()V",
        "no stack-trace capture — deliberately silent",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("java/lang/Exception", "getMessage",      "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot>) { f.push_ref(v.new_string("")); });
    vm.register_noop("java/lang/RuntimeException", "printStackTrace", "()V",
        "no stack-trace capture — deliberately silent",
        [](VM&, Frame&, std::span<Slot>) {});

    // ── java.lang.Object ─────────────────────────────────────────────────────

    // Object.<init> has an interpreter fast path (fp_object_init) that
    // bypasses this lambda — hit count will always read 0 in the report.
    vm.register_noop("java/lang/Object", "<init>", "()V",
        "no fields to init (interpreter fast-path bypasses this lambda)",
        [](VM&, Frame&, std::span<Slot>) {});

    vm.register_native("java/lang/Object", "getClass",
        "()Ljava/lang/Class;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            ObjRef self = args[0].as_ref();
            HeapObject* obj = v.heap().deref(self);
            ClassDef* klass = obj ? obj->klass : nullptr;
            if (!klass) klass = v.loader().find_or_stub("java/lang/Object");
            f.push_ref(get_class_object(v, klass));
        });

    vm.register_native("java/lang/Object", "hashCode", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            f.push_int(static_cast<int32_t>(args[0].as_ref() * 2654435761u));
        });

    vm.register_native("java/lang/Object", "equals",
        "(Ljava/lang/Object;)Z",
        [](VM&, Frame& f, std::span<Slot> args) {
            f.push_int(args[0].as_ref() == args[1].as_ref() ? 1 : 0);
        });

    vm.register_native("java/lang/Object", "toString",
        "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            ObjRef self = args[0].as_ref();
            HeapObject* obj = v.heap().deref(self);
            std::string name = obj && obj->klass ? obj->klass->name : "Object";
            f.push_ref(v.new_string(name + "@" + std::to_string(self)));
        });

    // Proper wait/notify via the green-thread scheduler. wait() puts the
    // current thread in the Waiting state keyed on the monitor ObjRef and
    // swapcontexts out; notify()/notifyAll() flip matching waiters back to
    // Ready. The timed wait form still respects the timeout — if nobody
    // notifies, the waiter is woken by its own Sleeping-style wake_at
    // transition, which we implement by queuing it Sleeping instead.
    vm.register_native("java/lang/Object", "wait", "()V",
        [](VM& v, Frame&, std::span<Slot> args) {
            v.scheduler.wait_current(args[0].as_ref());
        });
    vm.register_native("java/lang/Object", "wait", "(J)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            Slot2 s2; s2.lo = args[1].raw; s2.hi = args[2].raw;
            int64_t ms = s2.as_long();
            if (ms <= 0) {
                v.scheduler.wait_current(args[0].as_ref());
            } else {
                // Real timed wait: Waiting state with a wake deadline, so a
                // notify() from another thread wakes us early (which plain
                // sleep wouldn't).
                v.scheduler.wait_current_timed(args[0].as_ref(), (uint64_t)ms);
            }
        });
    vm.register_native("java/lang/Object", "notify", "()V",
        [](VM& v, Frame&, std::span<Slot> args) {
            v.scheduler.notify_one(args[0].as_ref());
        });
    vm.register_native("java/lang/Object", "notifyAll", "()V",
        [](VM& v, Frame&, std::span<Slot> args) {
            v.scheduler.notify_all(args[0].as_ref());
        });

    // ── java.lang.Class ──────────────────────────────────────────────────────

    vm.register_native("java/lang/Class", "getName",
        "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            ClassDef* klass = class_from_object(v, args[0].as_ref());
            std::string name = klass ? klass->name : "unknown";
            std::replace(name.begin(), name.end(), '/', '.');
            f.push_ref(v.new_string(name));
        });

    vm.register_native("java/lang/Class", "isArray", "()Z",
        [](VM& v, Frame& f, std::span<Slot> args) {
            ClassDef* k = class_from_object(v, args[0].as_ref());
            f.push_int((k && !k->name.empty() && k->name[0] == '[') ? 1 : 0);
        });
    vm.register_native("java/lang/Class", "isInterface", "()Z",
        [](VM&, Frame& f, std::span<Slot>) {
            // ClassDef doesn't store class-level access flags today; nothing
            // in our game set checks this path materially. Return false.
            f.push_int(0);
        });

    // BIOS Class.newInstance() calls these two private leaves: newInstance0
    // allocates, newInstance1 invokes <init>()V on the fresh instance.
    vm.register_noop("java/lang/Class", "newInstance0",
        "()Ljava/lang/Object;",
        "BIOS newInstance leaf: alloc only (no ctor)",
        [](VM& v, Frame& f, std::span<Slot> args) {
            ClassDef* klass = class_from_object(v, args[0].as_ref());
            if (!klass) { f.push_ref(NULL_REF); return; }
            f.push_ref(v.new_object(klass));
        });
    vm.register_noop("java/lang/Class", "newInstance1",
        "(Ljava/lang/Object;)V",
        "BIOS newInstance leaf: invoke <init>()V on the freshly allocated obj",
        [](VM& v, Frame&, std::span<Slot> args) {
            ObjRef obj = args[1].as_ref();
            if (obj == NULL_REF) return;
            HeapObject* ho = v.heap().deref(obj);
            if (!ho || !ho->klass) return;
            if (auto* init = ho->klass->resolve_virtual("<init>", "()V"))
                v.invoke(init, ho->klass, {Slot::from_ref(obj)});
        });

    vm.register_native("java/lang/Class", "forName",
        "(Ljava/lang/String;)Ljava/lang/Class;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string name = v.string_value(args[0].as_ref());
            std::replace(name.begin(), name.end(), '.', '/');
            ClassDef* klass = v.loader().find(name);
            // Stubs (no source file parsed) are legitimate for framework
            // classes whose impl is entirely native — java/lang/Class,
            // java/lang/Thread, every javax.microedition.* that we handle via
            // register_native. Throwing ClassNotFoundException on those broke
            // Galaxy on Fire, which calls Class.forName("java.lang.Class") as
            // a cheap "do we have a real JVM" probe during boot. Accept any
            // ClassDef the runtime has registered — the caller only gets a
            // reflective handle and real method lookup still goes through
            // the normal invokevirtual path.
            if (!klass) {
                ClassDef* exk = v.loader().find_or_stub("java/lang/ClassNotFoundException");
                ObjRef ex = v.heap().alloc_object(exk, 0);
                throw JvmException{ex, "ClassNotFoundException: " + name, {}};
            }
            f.push_ref(get_class_object(v, klass));
        });

    vm.register_native("java/lang/Class", "getResourceAsStream",
        "(Ljava/lang/String;)Ljava/io/InputStream;",
        [&jar](VM& v, Frame& f, std::span<Slot> args) {
            std::string requested = v.string_value(args[1].as_ref());
            std::string path = jar.resolve(requested);
            if (getenv("J2ME_TRACE_RES"))
                fprintf(stderr, "[res] getResourceAsStream(\"%s\") -> %s\n",
                        requested.c_str(),
                        path.empty() ? "NOT FOUND" : path.c_str());
            if (path.empty()) {
                fprintf(stderr, "[native] getResourceAsStream: not found: %s\n",
                        requested.c_str());
                f.push_ref(NULL_REF);
                return;
            }

            ClassDef* isClass = v.loader().find_or_stub("java/io/InputStream");
            ObjRef stream = v.heap().alloc_object(isClass, 0);
            g_streams[stream] = StreamEntry{jar.get(path), 0};
            f.push_ref(stream);
        });

    // ── java.io.InputStream / DataInputStream ─────────────────────────────────

    auto stream_read1 = [](VM&, Frame& f, std::span<Slot> args) {
        ObjRef self = args[0].as_ref();
        auto it = g_streams.find(self);
        if (it == g_streams.end() || it->second.pos >= (int32_t)it->second.data.size()) {
            f.push_int(-1); return;
        }
        f.push_int(static_cast<uint8_t>(it->second.data[it->second.pos++]));
    };
    vm.register_native("java/io/InputStream",    "read", "()I", stream_read1);
    vm.register_native("java/io/DataInputStream","read", "()I", stream_read1);

    auto stream_read_buf = [](VM& v, Frame& f, std::span<Slot> args) {
        ObjRef self = args[0].as_ref(), buf = args[1].as_ref();
        auto it = g_streams.find(self);
        if (it == g_streams.end()) { f.push_int(-1); return; }
        StreamEntry& s = it->second;
        HeapObject* arr = v.heap().deref(buf);
        int32_t cap   = arr ? arr->array_length() : 0;
        int32_t avail = static_cast<int32_t>(s.data.size()) - s.pos;
        int32_t n     = std::min(cap, avail);
        if (n <= 0) { f.push_int(-1); return; }
        std::memcpy(arr->array_bytes(), s.data.data() + s.pos, n);
        s.pos += n;
        f.push_int(n);
    };
    vm.register_native("java/io/InputStream",    "read", "([B)I", stream_read_buf);
    vm.register_native("java/io/DataInputStream","read", "([B)I", stream_read_buf);

    auto stream_read_range = [](VM& v, Frame& f, std::span<Slot> args) {
        ObjRef self = args[0].as_ref(), buf = args[1].as_ref();
        int32_t off = args[2].as_int(), len = args[3].as_int();
        auto it = g_streams.find(self);
        if (it == g_streams.end()) { f.push_int(-1); return; }
        StreamEntry& s = it->second;
        HeapObject* arr = v.heap().deref(buf);
        if (!arr) { f.push_int(-1); return; }
        // Spec (InputStream.read): throw IndexOutOfBoundsException if
        // off<0, len<0, or len > b.length - off. Clamp len to fit so a
        // hostile JAR can't push past the array end with off+len > size.
        int32_t alen = arr->array_length();
        if (off < 0 || len < 0 || off > alen) { f.push_int(-1); return; }
        if (len > alen - off) len = alen - off;
        int32_t avail = static_cast<int32_t>(s.data.size()) - s.pos;
        int32_t n = std::min(len, avail);
        if (n <= 0) { f.push_int(-1); return; }
        std::memcpy(arr->array_bytes() + off, s.data.data() + s.pos, n);
        s.pos += n;
        f.push_int(n);
    };
    vm.register_native("java/io/InputStream",    "read", "([BII)I", stream_read_range);
    vm.register_native("java/io/DataInputStream","read", "([BII)I", stream_read_range);

    vm.register_native("java/io/InputStream", "available", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_streams.find(args[0].as_ref());
            if (it == g_streams.end()) { f.push_int(0); return; }
            int32_t r = static_cast<int32_t>(it->second.data.size()) - it->second.pos;
            f.push_int(std::max(0, r));
        });

    vm.register_native("java/io/InputStream", "close", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_streams.erase(args[0].as_ref());
        });
    vm.register_native("java/io/DataInputStream", "close", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_streams.erase(args[0].as_ref());
        });

    // available() returns bytes remaining. Galaxy on Fire's asset loader
    // uses this to allocate a `new byte[in.available()]` and then read into
    // it; returning 0 (the default stub) made the game read zero bytes,
    // decide the file was empty, retry from the top, and cycle forever on
    // items/stations/ships.txt + the logo PNGs. Covering both InputStream
    // and DataInputStream with the same body because the stream ref is the
    // same entry in g_streams regardless of wrapper.
    auto stream_available = [](VM&, Frame& f, std::span<Slot> args) {
        auto it = g_streams.find(args[0].as_ref());
        int remaining = 0;
        if (it != g_streams.end()) {
            auto& s = it->second;
            remaining = std::max<int>(0, (int)s.data.size() - s.pos);
        }
        f.push_int(remaining);
    };
    vm.register_native("java/io/InputStream",     "available", "()I", stream_available);
    vm.register_native("java/io/DataInputStream", "available", "()I", stream_available);

    vm.register_native("java/io/DataInputStream", "<init>",
        "(Ljava/io/InputStream;)V",
        [](VM&, Frame&, std::span<Slot> args) {
            ObjRef self = args[0].as_ref(), src = args[1].as_ref();
            auto it = g_streams.find(src);
            if (it != g_streams.end()) {
                g_streams[self] = std::move(it->second);
                g_streams.erase(it);
            }
        });

    vm.register_native("java/io/DataInputStream", "readShort", "()S",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_streams.find(args[0].as_ref());
            if (it == g_streams.end() || it->second.pos + 2 > (int32_t)it->second.data.size())
                throw JvmException{NULL_REF, "EOFException"};
            StreamEntry& s = it->second;
            int16_t v = static_cast<int16_t>(
                (uint16_t(s.data[s.pos]) << 8) | s.data[s.pos+1]);
            s.pos += 2;
            f.push_int(v);
        });

    // readChar reads an unsigned 16-bit big-endian value as a Java char.
    // Wolfenstein RPG uses this to parse map data; stubbing it makes map
    // loading spin forever because the BSP stream appears to be all zeros.
    vm.register_native("java/io/DataInputStream", "readChar", "()C",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_streams.find(args[0].as_ref());
            if (it == g_streams.end() || it->second.pos + 2 > (int32_t)it->second.data.size())
                throw JvmException{NULL_REF, "EOFException"};
            StreamEntry& s = it->second;
            uint16_t v = (uint16_t(s.data[s.pos]) << 8) | uint16_t(s.data[s.pos+1]);
            s.pos += 2;
            f.push_int(v);
        });

    vm.register_native("java/io/DataInputStream", "readByte", "()B",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_streams.find(args[0].as_ref());
            if (it == g_streams.end() || it->second.pos >= (int32_t)it->second.data.size())
                throw JvmException{NULL_REF, "EOFException"};
            f.push_int(static_cast<int8_t>(it->second.data[it->second.pos++]));
        });

    vm.register_native("java/io/DataInputStream", "readInt", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_streams.find(args[0].as_ref());
            if (it == g_streams.end() || it->second.pos + 4 > (int32_t)it->second.data.size())
                throw JvmException{NULL_REF, "EOFException"};
            StreamEntry& s = it->second;
            int32_t v = (int32_t(s.data[s.pos  ]) << 24) |
                        (int32_t(s.data[s.pos+1]) << 16) |
                        (int32_t(s.data[s.pos+2]) <<  8) |
                         int32_t(s.data[s.pos+3]);
            s.pos += 4;
            f.push_int(v);
        });

    vm.register_native("java/io/DataInputStream", "readUTF", "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            auto it = g_streams.find(args[0].as_ref());
            if (it == g_streams.end() || it->second.pos + 2 > (int32_t)it->second.data.size())
                throw JvmException{NULL_REF, "EOFException"};
            StreamEntry& s = it->second;
            // Modified UTF-8: first 2 bytes are big-endian length
            uint16_t len = (uint16_t(s.data[s.pos]) << 8) | s.data[s.pos + 1];
            s.pos += 2;
            if (s.pos + len > (int32_t)s.data.size())
                throw JvmException{NULL_REF, "EOFException"};
            // Modified UTF-8 → standard UTF-8: collapse 0xC0 0x80 (the
            // MUTF-8 encoding of U+0000) into a single 0x00. Bejeweled
            // Twist's font alphabet table (/f) uses U+0000 as a glyph-row
            // separator; without this, charAt indices were off-by-N
            // and the menu rendered with garbled glyphs (offset chars).
            std::string str;
            str.reserve(len);
            for (size_t j = 0; j < len; ++j) {
                uint8_t b = (uint8_t)s.data[s.pos + j];
                if (b == 0xC0 && j + 1 < len &&
                    (uint8_t)s.data[s.pos + j + 1] == 0x80) {
                    str.push_back('\0');
                    ++j;
                } else {
                    str.push_back((char)b);
                }
            }
            s.pos += len;
            f.push_ref(v.new_string(str));
        });

    vm.register_native("java/io/DataInputStream", "readLong", "()J",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_streams.find(args[0].as_ref());
            if (it == g_streams.end() || it->second.pos + 8 > (int32_t)it->second.data.size())
                throw JvmException{NULL_REF, "EOFException"};
            StreamEntry& s = it->second;
            int64_t val = 0;
            for (int i = 0; i < 8; i++)
                val = (val << 8) | s.data[s.pos + i];
            s.pos += 8;
            f.push_long(val);
        });

    vm.register_native("java/io/DataInputStream", "readBoolean", "()Z",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_streams.find(args[0].as_ref());
            if (it == g_streams.end() || it->second.pos >= (int32_t)it->second.data.size())
                throw JvmException{NULL_REF, "EOFException"};
            f.push_int(it->second.data[it->second.pos++] != 0 ? 1 : 0);
        });

    vm.register_native("java/io/DataInputStream", "readUnsignedByte", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_streams.find(args[0].as_ref());
            if (it == g_streams.end() || it->second.pos >= (int32_t)it->second.data.size())
                throw JvmException{NULL_REF, "EOFException"};
            f.push_int(static_cast<uint8_t>(it->second.data[it->second.pos++]));
        });

    vm.register_native("java/io/DataInputStream", "readUnsignedShort", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_streams.find(args[0].as_ref());
            if (it == g_streams.end() || it->second.pos + 2 > (int32_t)it->second.data.size())
                throw JvmException{NULL_REF, "EOFException"};
            StreamEntry& s = it->second;
            uint16_t val = (uint16_t(s.data[s.pos]) << 8) | s.data[s.pos + 1];
            s.pos += 2;
            f.push_int(val);
        });

    vm.register_native("java/io/DataInputStream", "readFully", "([B)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            auto it = g_streams.find(args[0].as_ref());
            // No backing stream: typically the game wrapped a null
            // InputStream (e.g. getResourceAsStream returned null for a
            // missing JAR resource). Per spec readFully on a closed stream
            // throws IOException — EOFException is its subclass and is
            // what we already throw on the empty-tail case below, so we
            // raise it here too for consistency.
            if (it == g_streams.end())
                throw JvmException{NULL_REF, "EOFException"};
            ObjRef buf = args[1].as_ref();
            HeapObject* arr = v.heap().deref(buf);
            if (!arr) return;
            StreamEntry& s = it->second;
            int32_t len = arr->array_length();
            if (s.pos + len > (int32_t)s.data.size())
                throw JvmException{NULL_REF, "EOFException"};
            std::memcpy(arr->array_bytes(), s.data.data() + s.pos, len);
            s.pos += len;
        });

    vm.register_native("java/io/DataInputStream", "readFully", "([BII)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            auto it = g_streams.find(args[0].as_ref());
            if (it == g_streams.end())
                throw JvmException{NULL_REF, "EOFException"};
            ObjRef buf = args[1].as_ref();
            int32_t off = args[2].as_int(), len = args[3].as_int();
            HeapObject* arr = v.heap().deref(buf);
            if (!arr) return;
            StreamEntry& s = it->second;
            // Validate (off, len) window before any memcpy; spec says
            // readFully throws IndexOutOfBoundsException for bad ranges.
            int32_t alen = arr->array_length();
            if (off < 0 || len < 0 || off > alen || len > alen - off)
                throw JvmException{NULL_REF, "IndexOutOfBoundsException"};
            if (s.pos + len > (int32_t)s.data.size())
                throw JvmException{NULL_REF, "EOFException"};
            std::memcpy(arr->array_bytes() + off, s.data.data() + s.pos, len);
            s.pos += len;
        });

    // skip() and reset() — shared across InputStream, DataInputStream, ByteArrayInputStream
    auto stream_skip = [](VM&, Frame& f, std::span<Slot> args) {
        auto it = g_streams.find(args[0].as_ref());
        if (it == g_streams.end()) { f.push_long(0); return; }
        StreamEntry& s = it->second;
        // args[1],args[2] = long (lo,hi)
        Slot2 s2; s2.lo = args[1].raw; s2.hi = args[2].raw;
        int64_t n = s2.as_long();
        int64_t avail = (int64_t)s.data.size() - s.pos;
        int64_t skipped = std::min(n, avail);
        if (skipped < 0) skipped = 0;
        s.pos += (int32_t)skipped;
        f.push_long(skipped);
    };

    vm.register_native("java/io/InputStream",         "skip", "(J)J", stream_skip);
    vm.register_native("java/io/DataInputStream",     "skip", "(J)J", stream_skip);

    // DataInputStream.skipBytes(I)I — returns int, not long
    vm.register_native("java/io/DataInputStream", "skipBytes", "(I)I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_streams.find(args[0].as_ref());
            if (it == g_streams.end()) { f.push_int(0); return; }
            StreamEntry& s = it->second;
            int32_t n = args[1].as_int();
            int32_t avail = (int32_t)s.data.size() - s.pos;
            int32_t skipped = std::min(n, avail);
            if (skipped < 0) skipped = 0;
            s.pos += skipped;
            f.push_int(skipped);
        });

    auto stream_mark = [](VM&, Frame&, std::span<Slot> args) {
        auto it = g_streams.find(args[0].as_ref());
        if (it != g_streams.end()) it->second.mark = it->second.pos;
    };
    vm.register_native("java/io/InputStream",         "mark", "(I)V", stream_mark);
    vm.register_native("java/io/DataInputStream",     "mark", "(I)V", stream_mark);

    auto stream_reset = [](VM&, Frame&, std::span<Slot> args) {
        auto it = g_streams.find(args[0].as_ref());
        if (it != g_streams.end()) it->second.pos = it->second.mark;
    };
    vm.register_native("java/io/InputStream",         "reset", "()V", stream_reset);
    vm.register_native("java/io/DataInputStream",     "reset", "()V", stream_reset);

    vm.register_native("java/io/InputStream",         "markSupported", "()Z",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(1); });
    vm.register_native("java/io/DataInputStream",     "markSupported", "()Z",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(1); });

    // ── java.io.ByteArrayInputStream ─────────────────────────────────────────
    // MIDP games frequently wrap decoded resource data in a ByteArrayInputStream.

    auto bais_init = [](VM& v, Frame&, std::span<Slot> args) {
        ObjRef self     = args[0].as_ref();
        ObjRef arr_ref  = args[1].as_ref();
        HeapObject* arr = v.heap().deref(arr_ref);
        if (!arr) return;
        int32_t offset = 0, count = arr->array_length();
        if (args.size() >= 4) { offset = args[2].as_int(); count = args[3].as_int(); }
        StreamEntry se;
        uint8_t* bytes = reinterpret_cast<uint8_t*>(arr->array_bytes());
        se.data.assign(bytes + offset, bytes + offset + count);
        se.pos = 0;
        g_streams[self] = std::move(se);
    };
    vm.register_native("java/io/ByteArrayInputStream", "<init>", "([B)V",   bais_init);
    vm.register_native("java/io/ByteArrayInputStream", "<init>", "([BII)V", bais_init);
    vm.register_native("java/io/ByteArrayInputStream", "read",   "()I",     stream_read1);
    vm.register_native("java/io/ByteArrayInputStream", "read",   "([B)I",   stream_read_buf);
    vm.register_native("java/io/ByteArrayInputStream", "read",   "([BII)I", stream_read_range);
    vm.register_native("java/io/ByteArrayInputStream", "available", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_streams.find(args[0].as_ref());
            if (it == g_streams.end()) { f.push_int(0); return; }
            f.push_int(std::max(0, (int32_t)it->second.data.size() - it->second.pos));
        });
    vm.register_native("java/io/ByteArrayInputStream", "close", "()V",
        [](VM&, Frame&, std::span<Slot> args) { g_streams.erase(args[0].as_ref()); });
    vm.register_native("java/io/ByteArrayInputStream", "skip",  "(J)J", stream_skip);
    vm.register_native("java/io/ByteArrayInputStream", "mark",  "(I)V", stream_mark);
    vm.register_native("java/io/ByteArrayInputStream", "reset", "()V",  stream_reset);
    vm.register_native("java/io/ByteArrayInputStream", "markSupported", "()Z",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(1); });

    // ── java.io.ByteArrayOutputStream ─────────────────────────────────────────
    // Keyed the same way as input streams — writes accumulate into
    // g_streams[self].data; toByteArray() materialises the buffer.
    vm.register_native("java/io/ByteArrayOutputStream", "<init>", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_streams[args[0].as_ref()] = StreamEntry{};
        });
    vm.register_native("java/io/ByteArrayOutputStream", "<init>", "(I)V",
        [](VM&, Frame&, std::span<Slot> args) {
            StreamEntry se;
            se.data.reserve((size_t)std::max(0, args[1].as_int()));
            g_streams[args[0].as_ref()] = std::move(se);
        });
    vm.register_native("java/io/ByteArrayOutputStream", "write", "(I)V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto& s = g_streams[args[0].as_ref()];
            s.data.push_back((uint8_t)(args[1].as_int() & 0xFF));
        });
    vm.register_native("java/io/ByteArrayOutputStream", "write", "([BII)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            auto& s  = g_streams[args[0].as_ref()];
            HeapObject* arr = v.heap().deref(args[1].as_ref());
            if (!arr) return;
            int32_t off = args[2].as_int(), len = args[3].as_int();
            int32_t alen = arr->array_length();
            if (off < 0 || len < 0 || off + len > alen) return;
            uint8_t* bytes = reinterpret_cast<uint8_t*>(arr->array_bytes());
            s.data.insert(s.data.end(), bytes + off, bytes + off + len);
        });
    vm.register_native("java/io/ByteArrayOutputStream", "size", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_streams.find(args[0].as_ref());
            f.push_int(it == g_streams.end() ? 0 : (int32_t)it->second.data.size());
        });
    vm.register_native("java/io/ByteArrayOutputStream", "reset", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto it = g_streams.find(args[0].as_ref());
            if (it != g_streams.end()) it->second.data.clear();
        });
    vm.register_noop("java/io/ByteArrayOutputStream", "close", "()V",
        "in-memory buffer; games often reuse after close",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("java/io/ByteArrayOutputStream", "flush", "()V",
        "in-memory buffer; nothing to flush",
        [](VM&, Frame&, std::span<Slot>) {});
    // ── java.io.DataOutputStream ──────────────────────────────────────────────
    // Wraps another OutputStream. We track the underlying stream ref and
    // forward writes to its entry in g_streams.
    static std::unordered_map<ObjRef, ObjRef> g_dos_wraps;  // dos -> underlying

    auto dos_target = [](ObjRef dos) -> StreamEntry* {
        auto it = g_dos_wraps.find(dos);
        if (it == g_dos_wraps.end()) return nullptr;
        auto sit = g_streams.find(it->second);
        return sit == g_streams.end() ? nullptr : &sit->second;
    };

    vm.register_native("java/io/DataOutputStream", "<init>",
        "(Ljava/io/OutputStream;)V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_dos_wraps[args[0].as_ref()] = args[1].as_ref();
        });
    vm.register_native("java/io/DataOutputStream", "write", "(I)V",
        [dos_target](VM&, Frame&, std::span<Slot> args) {
            if (auto* s = dos_target(args[0].as_ref()))
                s->data.push_back((uint8_t)(args[1].as_int() & 0xFF));
        });
    vm.register_native("java/io/DataOutputStream", "writeByte", "(I)V",
        [dos_target](VM&, Frame&, std::span<Slot> args) {
            if (auto* s = dos_target(args[0].as_ref()))
                s->data.push_back((uint8_t)(args[1].as_int() & 0xFF));
        });
    vm.register_native("java/io/DataOutputStream", "writeBoolean", "(Z)V",
        [dos_target](VM&, Frame&, std::span<Slot> args) {
            if (auto* s = dos_target(args[0].as_ref()))
                s->data.push_back(args[1].as_int() ? 1 : 0);
        });
    vm.register_native("java/io/DataOutputStream", "writeShort", "(I)V",
        [dos_target](VM&, Frame&, std::span<Slot> args) {
            if (auto* s = dos_target(args[0].as_ref())) {
                int32_t v = args[1].as_int();
                s->data.push_back((uint8_t)((v >> 8) & 0xFF));
                s->data.push_back((uint8_t)(v & 0xFF));
            }
        });
    vm.register_native("java/io/DataOutputStream", "writeChar", "(I)V",
        [dos_target](VM&, Frame&, std::span<Slot> args) {
            if (auto* s = dos_target(args[0].as_ref())) {
                int32_t v = args[1].as_int();
                s->data.push_back((uint8_t)((v >> 8) & 0xFF));
                s->data.push_back((uint8_t)(v & 0xFF));
            }
        });
    vm.register_native("java/io/DataOutputStream", "writeInt", "(I)V",
        [dos_target](VM&, Frame&, std::span<Slot> args) {
            if (auto* s = dos_target(args[0].as_ref())) {
                int32_t v = args[1].as_int();
                s->data.push_back((uint8_t)((v >> 24) & 0xFF));
                s->data.push_back((uint8_t)((v >> 16) & 0xFF));
                s->data.push_back((uint8_t)((v >> 8)  & 0xFF));
                s->data.push_back((uint8_t)(v & 0xFF));
            }
        });
    vm.register_native("java/io/DataOutputStream", "writeLong", "(J)V",
        [dos_target](VM&, Frame&, std::span<Slot> args) {
            if (auto* s = dos_target(args[0].as_ref())) {
                Slot2 s2; s2.lo = args[1].raw; s2.hi = args[2].raw;
                int64_t v = s2.as_long();
                for (int i = 7; i >= 0; --i)
                    s->data.push_back((uint8_t)((v >> (i * 8)) & 0xFF));
            }
        });
    vm.register_native("java/io/DataOutputStream", "writeUTF",
        "(Ljava/lang/String;)V",
        [dos_target](VM& v, Frame&, std::span<Slot> args) {
            auto* s = dos_target(args[0].as_ref());
            if (!s) return;
            std::string str = v.string_value(args[1].as_ref());
            // Modified UTF-8 (short BE length prefix + raw bytes; good enough
            // for ASCII which is all J2ME games typically store).
            uint16_t len = (uint16_t)std::min(str.size(), (size_t)0xFFFF);
            s->data.push_back((uint8_t)(len >> 8));
            s->data.push_back((uint8_t)(len & 0xFF));
            s->data.insert(s->data.end(), str.begin(), str.begin() + len);
        });
    vm.register_native("java/io/DataOutputStream", "write", "([BII)V",
        [dos_target](VM& v, Frame&, std::span<Slot> args) {
            auto* s = dos_target(args[0].as_ref());
            if (!s) return;
            HeapObject* arr = v.heap().deref(args[1].as_ref());
            if (!arr) return;
            int32_t off = args[2].as_int(), len = args[3].as_int();
            int32_t alen = arr->array_length();
            if (off < 0 || len < 0 || off + len > alen) return;
            uint8_t* bytes = reinterpret_cast<uint8_t*>(arr->array_bytes());
            s->data.insert(s->data.end(), bytes + off, bytes + off + len);
        });
    vm.register_noop("java/io/DataOutputStream", "flush", "()V",
        "forwards to underlying; we write immediately",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("java/io/DataOutputStream", "close", "()V",
        "wrapper; underlying stream lifetime managed by the ref",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("java/io/DataOutputStream", "size", "()I",
        [dos_target](VM&, Frame& f, std::span<Slot> args) {
            auto* s = dos_target(args[0].as_ref());
            f.push_int(s ? (int32_t)s->data.size() : 0);
        });

    vm.register_native("java/io/ByteArrayOutputStream", "toByteArray", "()[B",
        [](VM& v, Frame& f, std::span<Slot> args) {
            auto it = g_streams.find(args[0].as_ref());
            size_t n = (it == g_streams.end()) ? 0 : it->second.data.size();
            ObjRef arr = v.heap().alloc_prim_array(
                ArrayType::Byte, (int32_t)n, v.loader().find_or_stub("[B"));
            if (arr != NULL_REF && n > 0) {
                HeapObject* ao = v.heap().deref(arr);
                std::memcpy(ao->array_bytes(), it->second.data.data(), n);
            }
            f.push_ref(arr);
        });

    // ── java.lang.String ─────────────────────────────────────────────────────

    vm.register_noop("java/lang/String", "<init>", "()V",
        "String(): empty default; field_slots already zeroed",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("java/lang/String", "<init>", "(Ljava/lang/String;)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            ObjRef self = args[0].as_ref(), src = args[1].as_ref();
            if (src == NULL_REF) return;
            HeapObject* sobj = v.heap().deref(src);
            HeapObject* dobj = v.heap().deref(self);
            if (sobj && dobj && sobj->data_words >= 2 && dobj->data_words >= 2) {
                dobj->field(0) = sobj->field(0);  // char[] ref
                dobj->field(1) = sobj->field(1);  // count
            }
        });

    // String from char array: chars[off..off+count)
    auto string_init_chars = [](VM& v, Frame&, std::span<Slot> args,
                                int32_t off, int32_t count) {
        ObjRef self = args[0].as_ref();
        ObjRef src_arr = args[1].as_ref();
        HeapObject* dobj = v.heap().deref(self);
        if (!dobj || dobj->data_words < 2) return;
        if (src_arr == NULL_REF || count < 0) {
            dobj->field(0) = Slot::from_ref(NULL_REF);
            dobj->field(1) = Slot::from_int(0);
            return;
        }
        HeapObject* src = v.heap().deref(src_arr);
        int32_t src_len = src ? src->array_length() : 0;
        if (off < 0 || off > src_len || off + count > src_len) {
            off = 0;
            if (count > src_len) count = src_len;
        }
        ObjRef new_arr = v.heap().alloc_prim_array(
            ArrayType::Char, count, v.loader().find_or_stub("[C"));
        HeapObject* narr = v.heap().deref(new_arr);
        uint16_t* dst = narr->array_shorts();
        uint16_t* ss  = src->array_shorts();
        for (int32_t i = 0; i < count; ++i) dst[i] = ss[off + i];
        dobj->field(0) = Slot::from_ref(new_arr);
        dobj->field(1) = Slot::from_int(count);
        if (std::getenv("J2ME_TRACE_CHAR")) {
            fprintf(stderr, "[char] String.<init>([CII) len=%d \"", count);
            for (int32_t i = 0; i < count && i < 200; ++i) {
                uint16_t c = ss[off + i];
                if (c >= 0x20 && c < 0x7F) fputc((char)c, stderr);
                else fprintf(stderr, "<%x>", c);
            }
            fprintf(stderr, "\"\n");
        }
    };
    vm.register_native("java/lang/String", "<init>", "([C)V",
        [string_init_chars](VM& v, Frame& f, std::span<Slot> args) {
            HeapObject* src = v.heap().deref(args[1].as_ref());
            int32_t len = src ? src->array_length() : 0;
            string_init_chars(v, f, args, 0, len);
        });

    // String from byte array — treat bytes as ISO-8859-1 (CLDC default).
    auto string_init_bytes = [](VM& v, Frame&, std::span<Slot> args,
                                int32_t off, int32_t count) {
        ObjRef self = args[0].as_ref();
        ObjRef src_arr = args[1].as_ref();
        HeapObject* dobj = v.heap().deref(self);
        if (!dobj || dobj->data_words < 2) return;
        HeapObject* src = (src_arr != NULL_REF) ? v.heap().deref(src_arr) : nullptr;
        int32_t src_len = src ? src->array_length() : 0;
        if (off < 0) off = 0;
        if (count < 0) count = 0;
        if (off > src_len) { count = 0; off = 0; }
        else if (off + count > src_len) count = src_len - off;
        ObjRef new_arr = v.heap().alloc_prim_array(
            ArrayType::Char, count, v.loader().find_or_stub("[C"));
        HeapObject* narr = v.heap().deref(new_arr);
        uint16_t* dst = narr->array_shorts();
        if (src && count > 0) {
            const uint8_t* ss = src->array_bytes();
            for (int32_t i = 0; i < count; ++i) dst[i] = ss[off + i];
        }
        dobj->field(0) = Slot::from_ref(new_arr);
        dobj->field(1) = Slot::from_int(count);
    };
    vm.register_native("java/lang/String", "<init>", "([B)V",
        [string_init_bytes](VM& v, Frame& f, std::span<Slot> args) {
            HeapObject* src = v.heap().deref(args[1].as_ref());
            int32_t len = src ? src->array_length() : 0;
            string_init_bytes(v, f, args, 0, len);
        });
    vm.register_native("java/lang/String", "<init>", "([BII)V",
        [string_init_bytes](VM& v, Frame& f, std::span<Slot> args) {
            string_init_bytes(v, f, args, args[2].as_int(), args[3].as_int());
        });
    vm.register_native("java/lang/String", "<init>", "([BLjava/lang/String;)V",
        [string_init_bytes](VM& v, Frame& f, std::span<Slot> args) {
            // Ignore the encoding argument — treat as Latin-1.
            HeapObject* src = v.heap().deref(args[1].as_ref());
            int32_t len = src ? src->array_length() : 0;
            string_init_bytes(v, f, args, 0, len);
        });
    vm.register_native("java/lang/String", "<init>", "([BIILjava/lang/String;)V",
        [string_init_bytes](VM& v, Frame& f, std::span<Slot> args) {
            string_init_bytes(v, f, args, args[2].as_int(), args[3].as_int());
        });
    vm.register_native("java/lang/String", "<init>", "([CII)V",
        [string_init_chars](VM& v, Frame& f, std::span<Slot> args) {
            string_init_chars(v, f, args, args[2].as_int(), args[3].as_int());
        });

    vm.register_native("java/lang/String", "length", "()I",
        [](VM& v, Frame& f, std::span<Slot> args) {
            f.push_int(utf8_char_count(v.string_value(args[0].as_ref())));
        });

    vm.register_native("java/lang/String", "charAt", "(I)C",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string s = v.string_value(args[0].as_ref());
            int32_t idx = args[1].as_int();
            size_t byte_off = utf8_char_to_byte(s, idx);
            f.push_int(byte_off < s.size() ? utf8_decode_at(s, byte_off) : 0);
        });

    vm.register_native("java/lang/String", "equals",
        "(Ljava/lang/Object;)Z",
        [](VM& v, Frame& f, std::span<Slot> args) {
            f.push_int(v.string_value(args[0].as_ref()) ==
                       v.string_value(args[1].as_ref()) ? 1 : 0);
        });

    vm.register_native("java/lang/String", "valueOf", "(I)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            f.push_ref(v.new_string(std::to_string(args[0].as_int())));
        });

    vm.register_native("java/lang/String", "valueOf",
        "(Ljava/lang/Object;)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            f.push_ref(v.new_string(v.string_value(args[0].as_ref())));
        });

    vm.register_native("java/lang/String", "valueOf", "(C)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string s;
            s += static_cast<char>(args[0].as_int() & 0xFF);
            f.push_ref(v.new_string(s));
        });
    vm.register_native("java/lang/String", "valueOf", "(Z)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            f.push_ref(v.new_string(args[0].as_int() ? "true" : "false"));
        });
    vm.register_native("java/lang/String", "valueOf", "(J)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            int64_t lo = (uint32_t)args[0].as_int();
            int64_t hi = args[1].as_int();
            f.push_ref(v.new_string(std::to_string((hi << 32) | lo)));
        });
vm.register_native("java/lang/String", "valueOf", "([C)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            HeapObject* arr = v.heap().deref(args[0].as_ref());
            std::string s;
            if (arr) {
                int32_t len = arr->array_length();
                uint16_t* chars = arr->array_shorts();
                for (int32_t i = 0; i < len; ++i)
                    s += static_cast<char>(chars[i] & 0xFF);
            }
            f.push_ref(v.new_string(s));
        });
    vm.register_native("java/lang/String", "valueOf", "([CII)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            HeapObject* arr = v.heap().deref(args[0].as_ref());
            int32_t off = args[1].as_int(), count = args[2].as_int();
            std::string s;
            if (arr) {
                int32_t len = arr->array_length();
                if (off < 0) off = 0;
                if (off + count > len) count = len - off;
                uint16_t* chars = arr->array_shorts();
                for (int32_t i = 0; i < count; ++i)
                    s += static_cast<char>(chars[off + i] & 0xFF);
            }
            f.push_ref(v.new_string(s));
        });

    vm.register_native("java/lang/String", "indexOf", "(I)I",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string s = v.string_value(args[0].as_ref());
            int32_t ch = args[1].as_int();
            // Search character by character
            size_t off = 0;
            int32_t ci = 0;
            while (off < s.size()) {
                size_t start = off;
                uint16_t cp = utf8_decode_at(s, off);
                (void)start;
                if (cp == (uint16_t)ch) { f.push_int(ci); return; }
                ++ci;
            }
            f.push_int(-1);
        });

    vm.register_native("java/lang/String", "indexOf", "(II)I",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string s = v.string_value(args[0].as_ref());
            int32_t ch = args[1].as_int();
            int32_t fromIndex = args[2].as_int();
            size_t off = utf8_char_to_byte(s, fromIndex);
            int32_t ci = fromIndex;
            while (off < s.size()) {
                uint16_t cp = utf8_decode_at(s, off);
                if (cp == (uint16_t)ch) { f.push_int(ci); return; }
                ++ci;
            }
            f.push_int(-1);
        });

    vm.register_native("java/lang/String", "indexOf", "(Ljava/lang/String;I)I",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string s = v.string_value(args[0].as_ref());
            std::string p = v.string_value(args[1].as_ref());
            int32_t fromIndex = args[2].as_int();
            size_t byte_from = utf8_char_to_byte(s, fromIndex);
            auto byte_pos = s.find(p, byte_from);
            if (byte_pos == std::string::npos) { f.push_int(-1); return; }
            f.push_int(utf8_char_count(s.substr(0, byte_pos)));
        });

    vm.register_native("java/lang/String", "lastIndexOf", "(I)I",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string s = v.string_value(args[0].as_ref());
            int32_t ch = args[1].as_int();
            int32_t last = -1;
            size_t off = 0;
            int32_t ci = 0;
            while (off < s.size()) {
                uint16_t cp = utf8_decode_at(s, off);
                if (cp == (uint16_t)ch) last = ci;
                ++ci;
            }
            f.push_int(last);
        });

    vm.register_native("java/lang/String", "substring", "(II)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string s = v.string_value(args[0].as_ref());
            int32_t from = args[1].as_int(), to = args[2].as_int();
            f.push_ref(v.new_string(utf8_substring(s, from, to)));
        });

    vm.register_native("java/lang/String", "substring", "(I)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string s = v.string_value(args[0].as_ref());
            int32_t from = args[1].as_int();
            size_t byte_from = utf8_char_to_byte(s, from);
            f.push_ref(v.new_string(s.substr(byte_from)));
        });

    vm.register_native("java/lang/String", "startsWith",
        "(Ljava/lang/String;)Z",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string s = v.string_value(args[0].as_ref());
            std::string p = v.string_value(args[1].as_ref());
            f.push_int(s.substr(0, p.size()) == p ? 1 : 0);
        });

    vm.register_native("java/lang/String", "endsWith",
        "(Ljava/lang/String;)Z",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string s = v.string_value(args[0].as_ref());
            std::string p = v.string_value(args[1].as_ref());
            bool r = s.size() >= p.size() &&
                     s.compare(s.size()-p.size(), p.size(), p) == 0;
            f.push_int(r ? 1 : 0);
        });

    vm.register_native("java/lang/String", "trim", "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string s = v.string_value(args[0].as_ref());
            size_t l = s.find_first_not_of(" \t\r\n");
            size_t r = s.find_last_not_of(" \t\r\n");
            f.push_ref(v.new_string(l == std::string::npos ? "" : s.substr(l, r-l+1)));
        });

    vm.register_native("java/lang/String", "toLowerCase",
        "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string s = v.string_value(args[0].as_ref());
            std::transform(s.begin(), s.end(), s.begin(), ::tolower);
            f.push_ref(v.new_string(s));
        });

    vm.register_native("java/lang/String", "toUpperCase",
        "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string s = v.string_value(args[0].as_ref());
            std::transform(s.begin(), s.end(), s.begin(), ::toupper);
            f.push_ref(v.new_string(s));
        });

    vm.register_native("java/lang/String", "indexOf",
        "(Ljava/lang/String;)I",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string s = v.string_value(args[0].as_ref());
            std::string p = v.string_value(args[1].as_ref());
            auto byte_pos = s.find(p);
            if (byte_pos == std::string::npos) { f.push_int(-1); return; }
            // Convert byte offset to char index
            f.push_int(utf8_char_count(s.substr(0, byte_pos)));
        });

    vm.register_native("java/lang/String", "replace",
        "(CC)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string s = v.string_value(args[0].as_ref());
            char from = static_cast<char>(args[1].as_int());
            char to   = static_cast<char>(args[2].as_int());
            std::replace(s.begin(), s.end(), from, to);
            f.push_ref(v.new_string(s));
        });

    vm.register_native("java/lang/String", "concat",
        "(Ljava/lang/String;)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            f.push_ref(v.new_string(v.string_value(args[0].as_ref()) +
                                    v.string_value(args[1].as_ref())));
        });

    vm.register_native("java/lang/String", "compareTo",
        "(Ljava/lang/String;)I",
        [](VM& v, Frame& f, std::span<Slot> args) {
            f.push_int(v.string_value(args[0].as_ref())
                        .compare(v.string_value(args[1].as_ref())));
        });

    vm.register_native("java/lang/String", "equalsIgnoreCase",
        "(Ljava/lang/String;)Z",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string a = v.string_value(args[0].as_ref());
            std::string b = v.string_value(args[1].as_ref());
            std::transform(a.begin(), a.end(), a.begin(), ::tolower);
            std::transform(b.begin(), b.end(), b.begin(), ::tolower);
            f.push_int(a == b ? 1 : 0);
        });

    vm.register_native("java/lang/System", "getProperty",
        "(Ljava/lang/String;)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string key = v.string_value(args[0].as_ref());
            std::string val;
            if (key == "microedition.platform") {
                // Vendor profile drives the platform string the game
                // queries to detect what phone it's on. Strings here
                // mirror what real handsets reported and what
                // freej2me-plus emits per phone-type.
                extern std::string g_phone_type;
                if (g_phone_type == "nokia")              val = "Nokia/N95";
                else if (g_phone_type == "sony-ericsson") val = "SonyEricsson/K700i";
                else if (g_phone_type == "samsung")       val = "Samsung/SGH-D900";
                else if (g_phone_type == "motorola")      val = "Motorola/RAZR";
                else if (g_phone_type == "midp1")         val = "MIDP/1.0";
                else                                      val = "j2me-runtime";
            }
            else if (key == "microedition.encoding") val = "UTF-8";
            else if (key == "microedition.configuration") val = "CLDC-1.1";
            else if (key == "microedition.profiles") val = "MIDP-2.0";
            else if (key == "microedition.locale") val = "en-US";
            else if (key == "user.language") val = "en";
            else if (key == "user.country") val = "US";
            else if (key == "file.separator") val = "/";
            f.push_ref(val.empty() ? NULL_REF : v.new_string(val));
        });

    vm.register_native("java/lang/String", "getChars", "(II[CI)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            std::string s    = v.string_value(args[0].as_ref());
            int32_t srcBegin = args[1].as_int();
            int32_t srcEnd   = args[2].as_int();
            ObjRef dst       = args[3].as_ref();
            int32_t dstBegin = args[4].as_int();
            HeapObject* arr  = v.heap().deref(dst);
            if (!arr) return;
            size_t off = utf8_char_to_byte(s, srcBegin);
            for (int32_t i = 0; i < srcEnd - srcBegin && off < s.size(); ++i)
                arr->array_shorts()[dstBegin + i] = utf8_decode_at(s, off);
        });

    vm.register_native("java/lang/String", "toCharArray", "()[C",
        [](VM& v, Frame& f, std::span<Slot> args) {
            // new_string stores UTF-8 bytes one-per-char in the String's
            // internal char[]. For ASCII text that's identical to UTF-16, but
            // games may also modify the char[] in place (e.g. Spore inserts
            // 0xB6 wrap markers via new String(char[])). We pick the right
            // path by checking whether reserializing + decoding would round-
            // trip losslessly: if ANY char in the array is > 0x7F, the stored
            // representation is not ASCII-as-bytes, so fall back to UTF-8
            // decoding of the serialized bytes (handles Chinese/Latin-1
            // strings loaded via readUTF). Otherwise, directly copy — this
            // preserves game-inserted high chars like 0xB6.
            ObjRef self = args[0].as_ref();
            HeapObject* sobj = v.heap().deref(self);
            if (!sobj || sobj->data_words < 2) {
                ObjRef arr = v.heap().alloc_prim_array(ArrayType::Char, 0,
                                 v.loader().find_or_stub("[C"));
                f.push_ref(arr);
                return;
            }
            ObjRef src_arr = sobj->field(0).as_ref();
            int32_t src_len = sobj->field(1).as_int();
            if (src_len < 0) src_len = 0;
            HeapObject* src = (src_arr != NULL_REF) ? v.heap().deref(src_arr) : nullptr;
            uint16_t* schars = src ? src->array_shorts() : nullptr;

            // Does the char[] look like a valid UTF-8 byte stream? If yes,
            // it came from new_string(utf8) and we need to decode properly.
            // If it contains arbitrary high chars (like 0xB6 wrap markers a
            // game inserted via new String(char[])), direct-copy preserves
            // them instead of mis-merging with neighbors.
            bool looks_utf8 = true;
            if (schars) {
                for (int32_t i = 0; i < src_len; ) {
                    uint16_t c = schars[i];
                    if (c < 0x80) { i += 1; }
                    else if (c < 0xC2) { looks_utf8 = false; break; }
                    else if (c < 0xE0) {
                        if (i + 1 >= src_len ||
                            schars[i+1] < 0x80 || schars[i+1] >= 0xC0)
                            { looks_utf8 = false; break; }
                        i += 2;
                    } else if (c < 0xF0) {
                        if (i + 2 >= src_len ||
                            schars[i+1] < 0x80 || schars[i+1] >= 0xC0 ||
                            schars[i+2] < 0x80 || schars[i+2] >= 0xC0)
                            { looks_utf8 = false; break; }
                        i += 3;
                    } else { looks_utf8 = false; break; }
                }
            }

            if (!looks_utf8) {
                // Direct copy — each char is its own UTF-16 code unit.
                ObjRef arr = v.heap().alloc_prim_array(ArrayType::Char,
                                 src_len, v.loader().find_or_stub("[C"));
                HeapObject* obj = v.heap().deref(arr);
                if (schars && src_len > 0)
                    std::memcpy(obj->array_shorts(), schars,
                                src_len * sizeof(uint16_t));
                f.push_ref(arr);
                return;
            }

            // Valid UTF-8 bytes stored one-per-char — decode into code points.
            std::string s = v.string_value(self);
            int32_t char_len = utf8_char_count(s);
            ObjRef arr = v.heap().alloc_prim_array(ArrayType::Char,
                             char_len, v.loader().find_or_stub("[C"));
            HeapObject* obj = v.heap().deref(arr);
            size_t off = 0;
            for (int32_t i = 0; i < char_len && off < s.size(); ++i)
                obj->array_shorts()[i] = utf8_decode_at(s, off);
            f.push_ref(arr);
        });

    vm.register_native("java/lang/String", "getBytes", "()[B",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string s = v.string_value(args[0].as_ref());
            ObjRef arr = v.heap().alloc_prim_array(ArrayType::Byte,
                             static_cast<int32_t>(s.size()),
                             v.loader().find_or_stub("[B"));
            HeapObject* obj = v.heap().deref(arr);
            std::memcpy(obj->array_bytes(), s.data(), s.size());
            f.push_ref(arr);
        });

    vm.register_native("java/lang/String", "hashCode", "()I",
        [](VM& v, Frame& f, std::span<Slot> args) {
            // Java's standard hashCode: h = 31*h + c for each UTF-16 char
            std::string s = v.string_value(args[0].as_ref());
            int32_t h = 0;
            size_t off = 0;
            while (off < s.size())
                h = 31 * h + static_cast<int32_t>(utf8_decode_at(s, off));
            f.push_int(h);
        });

    // ── java.lang.StringBuffer ────────────────────────────────────────────────
    // Backed entirely by g_string_buffers — no heap fields used.

    vm.register_native("java/lang/StringBuffer", "<init>", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_string_buffers[args[0].as_ref()] = "";
        });

    vm.register_native("java/lang/StringBuffer", "<init>",
        "(Ljava/lang/String;)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            g_string_buffers[args[0].as_ref()] = v.string_value(args[1].as_ref());
        });

    vm.register_native("java/lang/StringBuffer", "<init>", "(I)V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_string_buffers[args[0].as_ref()] = "";  // capacity hint, ignore
        });

    vm.register_native("java/lang/StringBuffer", "append",
        "(Ljava/lang/String;)Ljava/lang/StringBuffer;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            ObjRef self = args[0].as_ref();
            std::string sv = v.string_value(args[1].as_ref());
            g_string_buffers[self] += sv;
            if (getenv("J2ME_TRACE_APPEND")) {
                static int s_a = 0;
                if (s_a < 200) {
                    fprintf(stderr, "[append] sb=%u += \"", self);
                    for (size_t i = 0; i < sv.size() && i < 40; ++i) {
                        uint8_t c = sv[i];
                        if (c >= 0x20 && c < 0x7F) fputc((char)c, stderr);
                        else fprintf(stderr, "<%02x>", c);
                    }
                    fprintf(stderr, "\" (len=%zu, was=%zu)\n", sv.size(), g_string_buffers[self].size() - sv.size());
                    s_a++;
                }
            }
            f.push_ref(self);
        });

    vm.register_native("java/lang/StringBuffer", "append",
        "(I)Ljava/lang/StringBuffer;",
        [](VM&, Frame& f, std::span<Slot> args) {
            ObjRef self = args[0].as_ref();
            g_string_buffers[self] += std::to_string(args[1].as_int());
            f.push_ref(self);
        });

    vm.register_native("java/lang/StringBuffer", "append",
        "(C)Ljava/lang/StringBuffer;",
        [](VM&, Frame& f, std::span<Slot> args) {
            ObjRef self = args[0].as_ref();
            g_string_buffers[self] += static_cast<char>(args[1].as_int() & 0xFF);
            f.push_ref(self);
        });

    vm.register_native("java/lang/StringBuffer", "append",
        "(Ljava/lang/Object;)Ljava/lang/StringBuffer;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            ObjRef self = args[0].as_ref();
            g_string_buffers[self] += v.string_value(args[1].as_ref());
            f.push_ref(self);
        });

    // Boolean / long / float / double overloads. Asphalt 3 3D does
    // `"s" + setFullScreen` which compiles to `append(Z)`; with no native
    // registered the runtime defaulted to returning null and every chained
    // toString() / further append then NPE'd at s.CanvasPlusInit@540.
    vm.register_native("java/lang/StringBuffer", "append",
        "(Z)Ljava/lang/StringBuffer;",
        [](VM&, Frame& f, std::span<Slot> args) {
            ObjRef self = args[0].as_ref();
            g_string_buffers[self] += (args[1].as_int() ? "true" : "false");
            f.push_ref(self);
        });
    vm.register_native("java/lang/StringBuffer", "append",
        "(J)Ljava/lang/StringBuffer;",
        [](VM&, Frame& f, std::span<Slot> args) {
            // Long args take 2 slots (lo then hi per our calling convention).
            ObjRef self = args[0].as_ref();
            int64_t v = (int64_t)(uint32_t)args[1].as_int()
                      | ((int64_t)args[2].as_int() << 32);
            g_string_buffers[self] += std::to_string(v);
            f.push_ref(self);
        });
    vm.register_native("java/lang/StringBuffer", "append",
        "(F)Ljava/lang/StringBuffer;",
        [](VM&, Frame& f, std::span<Slot> args) {
            ObjRef self = args[0].as_ref();
            g_string_buffers[self] += std::to_string(args[1].as_float());
            f.push_ref(self);
        });
    vm.register_native("java/lang/StringBuffer", "append",
        "(D)Ljava/lang/StringBuffer;",
        [](VM&, Frame& f, std::span<Slot> args) {
            ObjRef self = args[0].as_ref();
            double d;
            uint64_t bits = (uint64_t)(uint32_t)args[1].as_int()
                          | ((uint64_t)args[2].as_int() << 32);
            std::memcpy(&d, &bits, 8);
            g_string_buffers[self] += std::to_string(d);
            f.push_ref(self);
        });

    vm.register_native("java/lang/StringBuffer", "toString",
        "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            auto it = g_string_buffers.find(args[0].as_ref());
            const std::string& str = it != g_string_buffers.end() ? it->second : "";
            if (std::getenv("J2ME_TRACE_CHAR")) {
                fprintf(stderr, "[char] StringBuffer.toString() len=%zu bytes=\"", str.size());
                for (size_t i = 0; i < str.size() && i < 200; ++i) {
                    uint8_t c = str[i];
                    if (c >= 0x20 && c < 0x7F) fputc((char)c, stderr);
                    else fprintf(stderr, "<%02x>", c);
                }
                fprintf(stderr, "\"\n");
            }
            f.push_ref(v.new_string(str));
        });

    vm.register_native("java/lang/StringBuffer", "length", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_string_buffers.find(args[0].as_ref());
            f.push_int(it != g_string_buffers.end()
                       ? utf8_char_count(it->second) : 0);
        });

    vm.register_native("java/lang/StringBuffer", "delete",
        "(II)Ljava/lang/StringBuffer;",
        [](VM&, Frame& f, std::span<Slot> args) {
            ObjRef self = args[0].as_ref();
            int32_t from = args[1].as_int(), to = args[2].as_int();
            auto it = g_string_buffers.find(self);
            if (it != g_string_buffers.end()) {
                auto& s = it->second;
                size_t byte_from = utf8_char_to_byte(s, from);
                size_t byte_to   = utf8_char_to_byte(s, to);
                if (byte_from <= byte_to && byte_to <= s.size())
                    s.erase(byte_from, byte_to - byte_from);
            }
            f.push_ref(self);
        });

    // Single-char delete. Without this, games that strip a buffer one char
    // at a time in a loop (`while (buf.length() > 0) buf.deleteCharAt(0)`)
    // never make progress and hang. Orcs and Elves locks up at the start
    // menu without it.
    vm.register_native("java/lang/StringBuffer", "deleteCharAt",
        "(I)Ljava/lang/StringBuffer;",
        [](VM&, Frame& f, std::span<Slot> args) {
            ObjRef self = args[0].as_ref();
            int32_t idx = args[1].as_int();
            auto it = g_string_buffers.find(self);
            if (it != g_string_buffers.end()) {
                auto& s = it->second;
                size_t byte_off = utf8_char_to_byte(s, idx);
                size_t next     = utf8_char_to_byte(s, idx + 1);
                if (byte_off < s.size() && next <= s.size() && byte_off < next)
                    s.erase(byte_off, next - byte_off);
            }
            f.push_ref(self);
        });

    vm.register_native("java/lang/StringBuffer", "setLength", "(I)V",
        [](VM&, Frame&, std::span<Slot> args) {
            ObjRef self = args[0].as_ref();
            int32_t len = args[1].as_int();
            if (len < 0) len = 0;
            auto& s = g_string_buffers[self];
            if ((int32_t)s.size() > len) s.resize(len);
            else while ((int32_t)s.size() < len) s += '\0';
        });

    vm.register_native("java/lang/StringBuffer", "setCharAt", "(IC)V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto it = g_string_buffers.find(args[0].as_ref());
            if (it == g_string_buffers.end()) return;
            int32_t idx = args[1].as_int();
            char ch = (char)args[2].as_int();
            auto& s = it->second;
            // Simple byte-level set for ASCII
            size_t off = utf8_char_to_byte(s, idx);
            if (off < s.size()) s[off] = ch;
        });

    vm.register_native("java/lang/StringBuffer", "charAt", "(I)C",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_string_buffers.find(args[0].as_ref());
            int32_t idx = args[1].as_int();
            int32_t result = 0;
            if (it != g_string_buffers.end()) {
                size_t byte_off = utf8_char_to_byte(it->second, idx);
                if (byte_off < it->second.size())
                    result = utf8_decode_at(it->second, byte_off);
            }
            if (getenv("J2ME_TRACE_CHARAT") && it != g_string_buffers.end()) {
                static int s_c = 0;
                static ObjRef last_sb = NULL_REF;
                ObjRef sb = args[0].as_ref();
                // On new StringBuffer or idx==0, dump the content
                if (s_c < 400 && (sb != last_sb || idx == 0)) {
                    const std::string& s = it->second;
                    fprintf(stderr, "[sb] #%u content len=%zu: \"", sb, s.size());
                    for (size_t i = 0; i < s.size() && i < 80; ++i) {
                        uint8_t c = s[i];
                        if (c >= 0x20 && c < 0x7F) fputc((char)c, stderr);
                        else fprintf(stderr, "<%02x>", c);
                    }
                    fprintf(stderr, "\"\n");
                    last_sb = sb;
                    s_c++;
                }
                if (s_c < 400) {
                    fprintf(stderr, "[charAt] sb=%u idx=%d -> 0x%02x '%c'\n",
                            sb, idx, result,
                            (result>=0x20&&result<0x7F)?(char)result:'?');
                    s_c++;
                }
            }
            f.push_int(result);
        });

    // ── java.lang.Short / Byte / Boolean ─────────────────────────────────────
    // Share g_integers storage — they all hold a small int value.
    vm.register_native("java/lang/Short", "<init>", "(S)V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_integers[args[0].as_ref()] = (int16_t)args[1].as_int();
        });
    vm.register_native("java/lang/Short", "shortValue", "()S",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_integers.find(args[0].as_ref());
            f.push_int((int16_t)(it != g_integers.end() ? it->second : 0));
        });
    vm.register_native("java/lang/Short", "intValue", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_integers.find(args[0].as_ref());
            f.push_int(it != g_integers.end() ? it->second : 0);
        });
    vm.register_native("java/lang/Short", "toString", "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            auto it = g_integers.find(args[0].as_ref());
            f.push_ref(v.new_string(std::to_string(it != g_integers.end() ? it->second : 0)));
        });
    vm.register_native("java/lang/Byte", "<init>", "(B)V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_integers[args[0].as_ref()] = (int8_t)args[1].as_int();
        });
    vm.register_native("java/lang/Byte", "byteValue", "()B",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_integers.find(args[0].as_ref());
            f.push_int((int8_t)(it != g_integers.end() ? it->second : 0));
        });
    vm.register_native("java/lang/Boolean", "<init>", "(Z)V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_integers[args[0].as_ref()] = args[1].as_int() ? 1 : 0;
        });
    vm.register_native("java/lang/Boolean", "booleanValue", "()Z",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_integers.find(args[0].as_ref());
            f.push_int(it != g_integers.end() && it->second ? 1 : 0);
        });

    // ── java.lang.Integer ────────────────────────────────────────────────────

    vm.register_native("java/lang/Integer", "<init>", "(I)V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_integers[args[0].as_ref()] = args[1].as_int();
        });

    vm.register_native("java/lang/Integer", "toString", "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            auto it = g_integers.find(args[0].as_ref());
            f.push_ref(v.new_string(std::to_string(it != g_integers.end() ? it->second : 0)));
        });

    vm.register_native("java/lang/Integer", "intValue", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_integers.find(args[0].as_ref());
            f.push_int(it != g_integers.end() ? it->second : 0);
        });

    vm.register_native("java/lang/Integer", "parseInt",
        "(Ljava/lang/String;)I",
        [](VM& v, Frame& f, std::span<Slot> args) {
            try { f.push_int(std::stoi(v.string_value(args[0].as_ref()))); }
            catch (...) { f.push_int(0); }
        });

    vm.register_native("java/lang/Integer", "parseInt",
        "(Ljava/lang/String;I)I",
        [](VM& v, Frame& f, std::span<Slot> args) {
            try {
                f.push_int(std::stoi(v.string_value(args[0].as_ref()),
                                     nullptr, args[1].as_int()));
            } catch (...) { f.push_int(0); }
        });

    // Byte / Short parseXxx — sibling implementations of Integer.parseInt,
    // narrowed to the target type. Without these the auto-stub returns 0
    // which silently breaks any game whose level/asset loader reads byte
    // values from a text payload (Duke Nukem Bikini Project gets stuck on
    // its first level load without parseByte).
    vm.register_native("java/lang/Byte", "parseByte",
        "(Ljava/lang/String;)B",
        [](VM& v, Frame& f, std::span<Slot> args) {
            try { f.push_int((int8_t)std::stoi(v.string_value(args[0].as_ref()))); }
            catch (...) { f.push_int(0); }
        });
    vm.register_native("java/lang/Byte", "parseByte",
        "(Ljava/lang/String;I)B",
        [](VM& v, Frame& f, std::span<Slot> args) {
            try {
                f.push_int((int8_t)std::stoi(v.string_value(args[0].as_ref()),
                                             nullptr, args[1].as_int()));
            } catch (...) { f.push_int(0); }
        });
    vm.register_native("java/lang/Short", "parseShort",
        "(Ljava/lang/String;)S",
        [](VM& v, Frame& f, std::span<Slot> args) {
            try { f.push_int((int16_t)std::stoi(v.string_value(args[0].as_ref()))); }
            catch (...) { f.push_int(0); }
        });
    vm.register_native("java/lang/Short", "parseShort",
        "(Ljava/lang/String;I)S",
        [](VM& v, Frame& f, std::span<Slot> args) {
            try {
                f.push_int((int16_t)std::stoi(v.string_value(args[0].as_ref()),
                                              nullptr, args[1].as_int()));
            } catch (...) { f.push_int(0); }
        });

    vm.register_native("java/lang/Integer", "toString", "(I)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            f.push_ref(v.new_string(std::to_string(args[0].as_int())));
        });

    vm.register_native("java/lang/Integer", "valueOf",
        "(I)Ljava/lang/Integer;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            ClassDef* klass = v.loader().find_or_stub("java/lang/Integer");
            ObjRef obj = v.heap().alloc_object(klass, 0);
            g_integers[obj] = args[0].as_int();
            f.push_ref(obj);
        });

    vm.register_native("java/lang/Integer", "valueOf",
        "(Ljava/lang/String;)Ljava/lang/Integer;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            ClassDef* klass = v.loader().find_or_stub("java/lang/Integer");
            ObjRef obj = v.heap().alloc_object(klass, 0);
            try { g_integers[obj] = std::stoi(v.string_value(args[0].as_ref())); }
            catch (...) { g_integers[obj] = 0; }
            f.push_ref(obj);
        });

    // ── java.util.Hashtable ───────────────────────────────────────────────────

    // Value-based equality for Hashtable keys (Integer, String, or reference)
    auto obj_equals = [](VM& v, ObjRef a, ObjRef b) -> bool {
        if (a == b) return true;
        if (a == NULL_REF || b == NULL_REF) return false;
        // Check Integer equality
        auto ia = g_integers.find(a), ib = g_integers.find(b);
        if (ia != g_integers.end() && ib != g_integers.end())
            return ia->second == ib->second;
        // Check String equality
        HeapObject* oa = v.heap().deref(a);
        HeapObject* ob = v.heap().deref(b);
        if (oa && ob && oa->klass && ob->klass &&
            oa->klass->name == "java/lang/String" &&
            ob->klass->name == "java/lang/String")
            return v.string_value(a) == v.string_value(b);
        return false;
    };

    vm.register_fallback("java/util/Hashtable", "<init>", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_hashtables[args[0].as_ref()] = {};
        });

    vm.register_fallback("java/util/Hashtable", "put",
        "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;",
        [obj_equals](VM& v, Frame& f, std::span<Slot> args) {
            ObjRef self = args[0].as_ref(), key = args[1].as_ref(), val = args[2].as_ref();
            auto& map = g_hashtables[self];
            for (auto& [k, vi] : map) {
                if (obj_equals(v, k, key)) { ObjRef old = vi; vi = val; f.push_ref(old); return; }
            }
            map.push_back({key, val});
            f.push_ref(NULL_REF);
        });

    vm.register_fallback("java/util/Hashtable", "get",
        "(Ljava/lang/Object;)Ljava/lang/Object;",
        [obj_equals](VM& v, Frame& f, std::span<Slot> args) {
            ObjRef self = args[0].as_ref(), key = args[1].as_ref();
            auto& map = g_hashtables[self];
            for (auto& [k, vi] : map) {
                if (obj_equals(v, k, key)) { f.push_ref(vi); return; }
            }
            f.push_ref(NULL_REF);
        });

    vm.register_fallback("java/util/Hashtable", "containsKey",
        "(Ljava/lang/Object;)Z",
        [obj_equals](VM& v, Frame& f, std::span<Slot> args) {
            ObjRef self = args[0].as_ref(), key = args[1].as_ref();
            for (auto& [k, vi] : g_hashtables[self])
                if (obj_equals(v, k, key)) { f.push_int(1); return; }
            f.push_int(0);
        });

    vm.register_fallback("java/util/Hashtable", "size", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_hashtables.find(args[0].as_ref());
            f.push_int(it != g_hashtables.end()
                       ? static_cast<int32_t>(it->second.size()) : 0);
        });

    // ── java.util.Vector ─────────────────────────────────────────────────────

    vm.register_fallback("java/util/Vector", "<init>", "(I)V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_vectors[args[0].as_ref()] = {};
        });
    vm.register_fallback("java/util/Vector", "<init>", "(II)V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_vectors[args[0].as_ref()] = {};
        });
    vm.register_fallback("java/util/Vector", "<init>", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_vectors[args[0].as_ref()] = {};
        });

    vm.register_fallback("java/util/Vector", "addElement",
        "(Ljava/lang/Object;)V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_vectors[args[0].as_ref()].push_back(args[1].as_ref());
        });

    vm.register_fallback("java/util/Vector", "elementAt",
        "(I)Ljava/lang/Object;",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto& v = g_vectors[args[0].as_ref()];
            int32_t idx = args[1].as_int();
            f.push_ref(idx >= 0 && idx < (int32_t)v.size() ? v[idx] : NULL_REF);
        });

    vm.register_fallback("java/util/Vector", "size", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_vectors.find(args[0].as_ref());
            f.push_int(it != g_vectors.end()
                       ? static_cast<int32_t>(it->second.size()) : 0);
        });

    vm.register_fallback("java/util/Vector", "removeAllElements", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_vectors[args[0].as_ref()].clear();
        });

    vm.register_fallback("java/util/Vector", "removeElementAt", "(I)V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto& v = g_vectors[args[0].as_ref()];
            int32_t idx = args[1].as_int();
            if (idx >= 0 && idx < (int32_t)v.size())
                v.erase(v.begin() + idx);
        });

    vm.register_fallback("java/util/Vector", "insertElementAt",
        "(Ljava/lang/Object;I)V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto& v = g_vectors[args[0].as_ref()];
            ObjRef elem = args[1].as_ref();
            int32_t idx = args[2].as_int();
            if (idx >= 0 && idx <= (int32_t)v.size())
                v.insert(v.begin() + idx, elem);
            else
                v.push_back(elem);
        });

    vm.register_fallback("java/util/Vector", "isEmpty", "()Z",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_vectors.find(args[0].as_ref());
            f.push_int(it == g_vectors.end() || it->second.empty() ? 1 : 0);
        });

    vm.register_fallback("java/util/Vector", "contains",
        "(Ljava/lang/Object;)Z",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto& v = g_vectors[args[0].as_ref()];
            ObjRef elem = args[1].as_ref();
            for (auto r : v) if (r == elem) { f.push_int(1); return; }
            f.push_int(0);
        });

    vm.register_fallback("java/util/Vector", "removeElement",
        "(Ljava/lang/Object;)Z",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto& vec = g_vectors[args[0].as_ref()];
            ObjRef elem = args[1].as_ref();
            for (auto it = vec.begin(); it != vec.end(); ++it) {
                if (*it == elem) {
                    vec.erase(it);
                    f.push_int(1);
                    return;
                }
            }
            f.push_int(0);
        });

    vm.register_fallback("java/util/Vector", "indexOf",
        "(Ljava/lang/Object;)I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto& vec = g_vectors[args[0].as_ref()];
            ObjRef elem = args[1].as_ref();
            for (size_t i = 0; i < vec.size(); i++)
                if (vec[i] == elem) { f.push_int((int32_t)i); return; }
            f.push_int(-1);
        });

    vm.register_fallback("java/util/Vector", "lastElement",
        "()Ljava/lang/Object;",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto& vec = g_vectors[args[0].as_ref()];
            f.push_ref(vec.empty() ? NULL_REF : vec.back());
        });

    vm.register_fallback("java/util/Vector", "firstElement",
        "()Ljava/lang/Object;",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto& vec = g_vectors[args[0].as_ref()];
            f.push_ref(vec.empty() ? NULL_REF : vec.front());
        });

    vm.register_noop("java/util/Vector", "ensureCapacity", "(I)V",
        "underlying std::vector grows on demand; hint is ignored",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_fallback("java/util/Vector", "capacity", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto& vec = g_vectors[args[0].as_ref()];
            f.push_int(static_cast<int32_t>(vec.capacity()));
        });
    vm.register_fallback("java/util/Vector", "setSize", "(I)V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto& vec = g_vectors[args[0].as_ref()];
            int32_t sz = args[1].as_int();
            if (sz < 0) sz = 0;
            vec.resize(sz, NULL_REF);
        });
    vm.register_fallback("java/util/Vector", "copyInto",
        "([Ljava/lang/Object;)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            auto& vec = g_vectors[args[0].as_ref()];
            ObjRef arr_ref = args[1].as_ref();
            HeapObject* arr = v.heap().deref(arr_ref);
            if (!arr) return;
            int32_t len = arr->array_length();
            Slot* slots = arr->array_slots();
            for (int32_t i = 0; i < std::min((int32_t)vec.size(), len); ++i)
                slots[i] = Slot::from_ref(vec[i]);
        });
    vm.register_fallback("java/util/Vector", "setElementAt",
        "(Ljava/lang/Object;I)V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto& vec = g_vectors[args[0].as_ref()];
            int idx = args[2].as_int();
            if (idx >= 0 && idx < (int)vec.size())
                vec[idx] = args[1].as_ref();
        });

    // Vector.elements() → Enumeration
    static std::unordered_map<ObjRef, std::pair<ObjRef, int32_t>> g_enumerations;  // enum ref → (vector ref, pos)

    vm.register_fallback("java/util/Vector", "elements",
        "()Ljava/util/Enumeration;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            ObjRef vec_ref = args[0].as_ref();
            ObjRef en = v.new_object(v.loader().find_or_stub("java/util/Enumeration"));
            g_enumerations[en] = {vec_ref, 0};
            f.push_ref(en);
        });

    vm.register_native("java/util/Enumeration", "hasMoreElements", "()Z",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_enumerations.find(args[0].as_ref());
            if (it == g_enumerations.end()) { f.push_int(0); return; }
            auto& vec = g_vectors[it->second.first];
            f.push_int(it->second.second < (int32_t)vec.size() ? 1 : 0);
        });

    vm.register_native("java/util/Enumeration", "nextElement",
        "()Ljava/lang/Object;",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_enumerations.find(args[0].as_ref());
            if (it == g_enumerations.end()) { f.push_ref(NULL_REF); return; }
            auto& vec = g_vectors[it->second.first];
            if (it->second.second < (int32_t)vec.size())
                f.push_ref(vec[it->second.second++]);
            else
                f.push_ref(NULL_REF);
        });

    // ── java.lang.Float / Double bit-cast leaves ────────────────────────────
    // BIOS's Float.java / Double.java declare these native; games may also
    // call them directly.
    vm.register_native("java/lang/Float", "floatToIntBits", "(F)I",
        [](VM&, Frame& f, std::span<Slot> args) {
            float v = args[0].as_float();
            int32_t bits; std::memcpy(&bits, &v, 4);
            f.push_int(bits);
        });
    vm.register_native("java/lang/Float", "intBitsToFloat", "(I)F",
        [](VM&, Frame& f, std::span<Slot> args) {
            int32_t bits = args[0].as_int();
            float v; std::memcpy(&v, &bits, 4);
            f.push_float(v);
        });
    vm.register_native("java/lang/Double", "doubleToLongBits", "(D)J",
        [](VM&, Frame& f, std::span<Slot> args) {
            Slot2 s2; s2.lo = args[0].raw; s2.hi = args[1].raw;
            double v = s2.as_double();
            int64_t bits; std::memcpy(&bits, &v, 8);
            f.push_long(bits);
        });
    vm.register_native("java/lang/Double", "longBitsToDouble", "(J)D",
        [](VM&, Frame& f, std::span<Slot> args) {
            Slot2 s2; s2.lo = args[0].raw; s2.hi = args[1].raw;
            int64_t bits = s2.as_long();
            double v; std::memcpy(&v, &bits, 8);
            f.push_double(v);
        });

    // ── java.lang.Math ───────────────────────────────────────────────────────
    // sin/cos/sqrt have interpreter fast paths already; the rest route to libm.
    auto math_unary = [](double (*fn)(double)) {
        return NativeFunc([fn](VM&, Frame& f, std::span<Slot> args) {
            Slot2 s2; s2.lo = args[0].raw; s2.hi = args[1].raw;
            double r = fn(s2.as_double());
            f.push_double(r);
        });
    };
    vm.register_native("java/lang/Math", "sin",   "(D)D", math_unary(std::sin));
    vm.register_native("java/lang/Math", "cos",   "(D)D", math_unary(std::cos));
    vm.register_native("java/lang/Math", "tan",   "(D)D", math_unary(std::tan));
    vm.register_native("java/lang/Math", "sqrt",  "(D)D", math_unary(std::sqrt));
    vm.register_native("java/lang/Math", "ceil",  "(D)D", math_unary(std::ceil));
    vm.register_native("java/lang/Math", "floor", "(D)D", math_unary(std::floor));
    vm.register_native("java/lang/Math", "asin",  "(D)D", math_unary(std::asin));
    vm.register_native("java/lang/Math", "acos",  "(D)D", math_unary(std::acos));
    vm.register_native("java/lang/Math", "atan",  "(D)D", math_unary(std::atan));
    vm.register_native("java/lang/Math", "atan2", "(DD)D",
        [](VM&, Frame& f, std::span<Slot> args) {
            Slot2 a; a.lo = args[0].raw; a.hi = args[1].raw;
            Slot2 b; b.lo = args[2].raw; b.hi = args[3].raw;
            f.push_double(std::atan2(a.as_double(), b.as_double()));
        });

    vm.register_native("java/lang/Math", "abs", "(I)I",
        [](VM&, Frame& f, std::span<Slot> args) {
            int32_t v = args[0].as_int();
            f.push_int(v < 0 ? -v : v);
        });
    vm.register_native("java/lang/Math", "min", "(II)I",
        [](VM&, Frame& f, std::span<Slot> args) {
            f.push_int(std::min(args[0].as_int(), args[1].as_int()));
        });
    vm.register_native("java/lang/Math", "max", "(II)I",
        [](VM&, Frame& f, std::span<Slot> args) {
            f.push_int(std::max(args[0].as_int(), args[1].as_int()));
        });

    // ── java.lang.Character ──────────────────────────────────────────────────
    // CLDC 1.1 limits these to ISO-8859-1. ASCII coverage suffices for the
    // games we run — stub was returning 0 which broke e.g. Character.digit-
    // based base-32 parsing in Spore.

    vm.register_native("java/lang/Character", "isLowerCase", "(C)Z",
        [](VM&, Frame& f, std::span<Slot> args) {
            int c = args[0].as_int() & 0xFFFF;
            f.push_int((c >= 'a' && c <= 'z') ? 1 : 0);
        });
    vm.register_native("java/lang/Character", "isUpperCase", "(C)Z",
        [](VM&, Frame& f, std::span<Slot> args) {
            int c = args[0].as_int() & 0xFFFF;
            f.push_int((c >= 'A' && c <= 'Z') ? 1 : 0);
        });
    vm.register_native("java/lang/Character", "isDigit", "(C)Z",
        [](VM&, Frame& f, std::span<Slot> args) {
            int c = args[0].as_int() & 0xFFFF;
            f.push_int((c >= '0' && c <= '9') ? 1 : 0);
        });
    vm.register_native("java/lang/Character", "digit", "(CI)I",
        [](VM&, Frame& f, std::span<Slot> args) {
            int c = args[0].as_int() & 0xFFFF;
            int radix = args[1].as_int();
            int v = -1;
            if (radix >= 2 && radix <= 36) {
                if (c >= '0' && c <= '9') v = c - '0';
                else if (c >= 'a' && c <= 'z') v = c - 'a' + 10;
                else if (c >= 'A' && c <= 'Z') v = c - 'A' + 10;
                if (v >= radix) v = -1;
            }
            f.push_int(v);
        });
    vm.register_native("java/lang/Character", "toLowerCase", "(C)C",
        [](VM&, Frame& f, std::span<Slot> args) {
            int c = args[0].as_int() & 0xFFFF;
            if (c >= 'A' && c <= 'Z') c += 32;
            f.push_int(c);
        });
    vm.register_native("java/lang/Character", "toUpperCase", "(C)C",
        [](VM&, Frame& f, std::span<Slot> args) {
            int c = args[0].as_int() & 0xFFFF;
            if (c >= 'a' && c <= 'z') c -= 32;
            f.push_int(c);
        });

    // ── java.lang.Runtime ──────────────────────────────────────────────────────

    vm.register_native("java/lang/Runtime", "getRuntime", "()Ljava/lang/Runtime;",
        [](VM& v, Frame& f, std::span<Slot>) {
            f.push_ref(v.new_object(v.loader().find_or_stub("java/lang/Runtime")));
        });
    vm.register_native("java/lang/Runtime", "freeMemory", "()J",
        [](VM&, Frame& f, std::span<Slot>) { f.push_long(1024 * 1024); });
    vm.register_native("java/lang/Runtime", "totalMemory", "()J",
        [](VM&, Frame& f, std::span<Slot>) { f.push_long(2 * 1024 * 1024); });
    vm.register_noop("java/lang/Runtime", "gc", "()V",
        "host GC runs automatically; no manual collect",
        [](VM&, Frame&, std::span<Slot>) {});

    // ── java.lang.System ─────────────────────────────────────────────────────

    vm.register_native("java/lang/System", "currentTimeMillis", "()J",
        [](VM&, Frame& f, std::span<Slot>) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            f.push_long(vclock::current_time_millis_or(
                int64_t(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000));
        });

    vm.register_native("java/lang/System", "arraycopy",
        "(Ljava/lang/Object;ILjava/lang/Object;II)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            ObjRef src = args[0].as_ref();
            int32_t sp = args[1].as_int();
            ObjRef dst = args[2].as_ref();
            int32_t dp = args[3].as_int();
            int32_t n  = args[4].as_int();
            HeapObject* s = v.heap().deref(src);
            HeapObject* d = v.heap().deref(dst);
            if (!s || !d) throw JvmException{NULL_REF, "NullPointerException"};
            if (n == 0) return;

            // Element width from the array class descriptor. This used to be
            // an if-chain over "[B" / "[C" / "[S" / "[J" with everything else
            // falling through to a 4-byte Slot copy — which silently
            // corrupted the C heap for boolean[] (allocated 1 byte/element,
            // so a copy ran 4x past the end of both arrays) and truncated
            // double[] to half its data.
            auto width_of = [](const HeapObject* o) -> size_t {
                static const std::string k_empty;
                const std::string& n2 = o->klass ? o->klass->name : k_empty;
                if (n2.size() < 2 || n2[0] != '[') return sizeof(Slot);
                switch (n2[1]) {
                    case 'Z': case 'B': return 1;
                    case 'C': case 'S': return 2;
                    case 'J': case 'D': return 8;
                    default:            return sizeof(Slot);  // I, F, L…, [
                }
            };
            size_t w = width_of(s);
            // Mismatched element widths would mean reading and writing
            // different amounts — a real JVM throws ArrayStoreException here.
            if (w != width_of(d))
                throw JvmException{NULL_REF, "ArrayStoreException"};

            // Bounds. There was no check at all before: a negative index or
            // an over-long run memmove'd outside the heap object instead of
            // throwing. Compare in int64_t so srcPos + length can't wrap.
            int64_t slen = s->array_length(), dlen = d->array_length();
            if (n < 0 || sp < 0 || dp < 0 ||
                (int64_t)sp + n > slen || (int64_t)dp + n > dlen) {
                throw JvmException{NULL_REF,
                    "ArrayIndexOutOfBoundsException: arraycopy srcPos=" +
                    std::to_string(sp) + " dstPos=" + std::to_string(dp) +
                    " length=" + std::to_string(n) +
                    " srcLen=" + std::to_string(slen) +
                    " dstLen=" + std::to_string(dlen)};
            }

            std::memmove(d->array_bytes() + (size_t)dp * w,
                         s->array_bytes() + (size_t)sp * w,
                         (size_t)n * w);
        });

    vm.register_noop("java/lang/System", "gc", "()V",
        "host GC runs automatically; no manual collect",
        [](VM&, Frame&, std::span<Slot>) {});

    // ── java.lang.Thread ─────────────────────────────────────────────────────

    // java.lang.Thread — `start`, `sleep`, `currentThread` are registered in
    // graphics_natives.cpp (which has the scheduler/Display context). Only
    // the Runnable-taking constructor needs a no-op here — it's called by
    // the `new Thread(runnable)` bytecode before Thread.start captures the
    // runnable from g_thread_runnable.
    // BIOS Thread leaves — all no-ops for our cooperative scheduler.
    vm.register_noop("java/lang/Thread", "setPriority0", "(II)V",
        "cooperative scheduler; priority ignored",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("java/lang/Thread", "interrupt0", "()V",
        "no interrupt modelled",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("java/lang/Thread", "internalExit", "()V",
        "cooperative exit happens when the green thread returns",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("java/lang/Thread", "isAlive", "()Z",
        "best-effort: always report alive (until our scheduler tracks)",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(1); });
    vm.register_noop("java/lang/Thread", "activeCount", "()I",
        "not tracked; return 1",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(1); });

    vm.register_noop("java/lang/Thread", "<init>", "(Ljava/lang/Runnable;)V",
        "runnable captured separately in g_thread_runnable",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("java/lang/Thread", "<init>", "()V",
        "subclass-run thread; no state to init here",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("java/lang/Thread", "yield", "()V",
        [](VM& v, Frame&, std::span<Slot>) {
            // Actually yield to other green threads FIRST — independent of
            // the display state. Age of Heroes' M.startApp() calls a.f(-1)
            // which spins on Thread.yield() waiting for a worker to flip a
            // shared int, and only THEN calls Display.setCurrent. Gating
            // the swap on display.is_open() meant the worker never ran and
            // startup deadlocked.
            v.scheduler.yield();
            // Audio thread can't call into the interpreter directly; flush
            // any pending PlayerListener events (END_OF_MEDIA from EAS)
            // here on the Java-thread side. Cheap when the queue is empty.
            extern void drain_pending_player_events(VM& v);
            drain_pending_player_events(v);
            // Display.callSerially queue: games (Bejeweled Twist) drive
            // their entire frame loop through callSerially, so the queue
            // must drain at game frame rate, not just at the 10 Hz event
            // pump cadence. Cheap when empty.
            extern void drain_callserially_queue(VM& v);
            drain_callserially_queue(v);
            extern ObjRef g_current_displayable;
            Display& d = Display::instance();
            if (!d.is_open()) return;
            if (!d.flush()) throw QuitRequest{};
            ObjRef canvas = g_current_displayable;
            if (canvas == NULL_REF) return;
            auto presses  = d.take_key_presses();
            auto releases = d.take_key_releases();
            auto pointers = d.take_pointer_events();
            if (presses.empty() && releases.empty() && pointers.empty()) return;
            HeapObject* obj = v.heap().deref(canvas);
            if (!obj || !obj->klass) return;
            MethodDef* kp = obj->klass->resolve_virtual("keyPressed",  "(I)V");
            MethodDef* kr = obj->klass->resolve_virtual("keyReleased", "(I)V");
            MethodDef* pp = obj->klass->resolve_virtual("pointerPressed",  "(II)V");
            MethodDef* pr = obj->klass->resolve_virtual("pointerReleased", "(II)V");
            MethodDef* pd = obj->klass->resolve_virtual("pointerDragged",  "(II)V");
            for (int code : presses) if (kp) try {
                v.invoke(kp, obj->klass, {Slot::from_ref(canvas), Slot::from_int(code)});
            } catch (const QuitRequest&) { throw; } catch (...) {}
            for (int code : releases) if (kr) try {
                v.invoke(kr, obj->klass, {Slot::from_ref(canvas), Slot::from_int(code)});
            } catch (const QuitRequest&) { throw; } catch (...) {}
            for (auto& e : pointers) {
                MethodDef* m = nullptr;
                switch (e.kind) {
                    case Display::PointerKind::Pressed:  m = pp; break;
                    case Display::PointerKind::Released: m = pr; break;
                    case Display::PointerKind::Dragged:  m = pd; break;
                }
                if (!m) continue;
                try {
                    v.invoke(m, obj->klass, {Slot::from_ref(canvas),
                                              Slot::from_int(e.x), Slot::from_int(e.y)});
                } catch (const QuitRequest&) { throw; } catch (...) {}
            }
        });

    // ── javax.microedition.io.Connector ─────────────────────────────────────────
    // No real network. Return a fake HttpConnection that responds with HTTP 200
    // and "vserv:" headers — matches freej2me-plus's approach. Games using the
    // VServ ad SDK then think the ad fetch succeeded with no ad and proceed.
    auto make_fake_http = [](VM& v, std::span<Slot> args) {
        std::string url = v.string_value(args[0].as_ref());
        // For sms:// we return a MessageConnection so the cast in
        //   (MessageConnection) Connector.open("sms://…")
        // succeeds. Then newMessage/send below pretend the SMS went through,
        // which is what trial titles like KimCuong2 interpret as "registered".
        if (url.rfind("sms:", 0) == 0) {
            fprintf(stderr, "[net] Connector.open(%s) → fake MessageConnection\n",
                    url.c_str());
            ClassDef* mc = v.loader().find_or_stub(
                "javax/wireless/messaging/MessageConnection");
            return v.heap().alloc_object(mc, 0);
        }
        // tel:, cbs:, btspp:, … we don't simulate. Throw the standard
        // "transport unavailable" signal so games fall through.
        if (url.rfind("http:", 0) != 0 && url.rfind("https:", 0) != 0) {
            fprintf(stderr, "[net] Connector.open(%s) → ConnectionNotFoundException\n",
                    url.c_str());
            ClassDef* exk = v.loader().find_or_stub(
                "javax/microedition/io/ConnectionNotFoundException");
            ObjRef ex = v.heap().alloc_object(exk, 0);
            throw JvmException{ex,
                "ConnectionNotFoundException: " + url, {}};
        }
        fprintf(stderr, "[net] Connector.open(%s) → fake HTTP 200\n", url.c_str());
        ClassDef* httpKlass = v.loader().find_or_stub(
            "javax/microedition/io/HttpConnection");
        ObjRef ref = v.heap().alloc_object(httpKlass, 0);
        return ref;
    };
    vm.register_native("javax/microedition/io/Connector", "open",
        "(Ljava/lang/String;)Ljavax/microedition/io/Connection;",
        [make_fake_http](VM& v, Frame& f, std::span<Slot> args) {
            f.push_ref(make_fake_http(v, args));
        });
    vm.register_native("javax/microedition/io/Connector", "open",
        "(Ljava/lang/String;I)Ljavax/microedition/io/Connection;",
        [make_fake_http](VM& v, Frame& f, std::span<Slot> args) {
            f.push_ref(make_fake_http(v, args));
        });
    vm.register_native("javax/microedition/io/Connector", "open",
        "(Ljava/lang/String;IZ)Ljavax/microedition/io/Connection;",
        [make_fake_http](VM& v, Frame& f, std::span<Slot> args) {
            f.push_ref(make_fake_http(v, args));
        });

    // Connector.openDataInputStream(String) — open + get stream in one call.
    vm.register_native("javax/microedition/io/Connector",
        "openDataInputStream",
        "(Ljava/lang/String;)Ljava/io/DataInputStream;",
        [](VM& v, Frame& f, std::span<Slot>) {
            ClassDef* k = v.loader().find_or_stub("java/io/DataInputStream");
            f.push_ref(v.heap().alloc_object(k, 0));
        });
    vm.register_native("javax/microedition/io/Connector",
        "openOutputStream",
        "(Ljava/lang/String;)Ljava/io/OutputStream;",
        [](VM& v, Frame& f, std::span<Slot>) {
            ClassDef* k = v.loader().find_or_stub("java/io/OutputStream");
            f.push_ref(v.heap().alloc_object(k, 0));
        });
    vm.register_native("javax/microedition/io/Connector",
        "openInputStream",
        "(Ljava/lang/String;)Ljava/io/InputStream;",
        [](VM& v, Frame& f, std::span<Slot>) {
            ClassDef* k = v.loader().find_or_stub("java/io/InputStream");
            f.push_ref(v.heap().alloc_object(k, 0));
        });
    vm.register_native("javax/microedition/io/Connector",
        "openDataOutputStream",
        "(Ljava/lang/String;)Ljava/io/DataOutputStream;",
        [](VM& v, Frame& f, std::span<Slot>) {
            ClassDef* k = v.loader().find_or_stub("java/io/DataOutputStream");
            f.push_ref(v.heap().alloc_object(k, 0));
        });

    // StreamConnectionNotifier.acceptAndOpen — server socket accept. We have
    // no real network stack; return null which games typically treat as
    // "no connection yet" and retry (or bail cleanly).
    vm.register_stub("javax/microedition/io/StreamConnectionNotifier",
        "acceptAndOpen", "()Ljavax/microedition/io/StreamConnection;",
        "no real network backend; accept never completes",
        [](VM&, Frame& f, std::span<Slot>) { f.push_ref(NULL_REF); });

    // ── Interface methods on Connection/InputConnection/OutputConnection ────
    // The MIDP IO type hierarchy:
    //   Connection (close)
    //     ├── InputConnection (openInputStream / openDataInputStream)
    //     └── OutputConnection (openOutputStream / openDataOutputStream)
    // Concrete classes (HttpConnection, ContentConnection, FileConnection,
    // SocketConnection) all extend these. Many games hold their refs as
    // the interface type, so the constant-pool methodref is on the interface,
    // not the concrete class. Register on the interfaces directly.
    //
    // Defensive-call pattern (very common at startup):
    //   try { Connection c = Connector.open(url); c.close(); }
    // We give them all the interface methods they need to no-op cleanly.

    vm.register_noop("javax/microedition/io/Connection",
        "close", "()V",
        "no real network/file connection; close is a no-op",
        [](VM&, Frame&, std::span<Slot>) {});

    auto stub_input_stream = [](VM& v, Frame& f, std::span<Slot>) {
        ClassDef* k = v.loader().find_or_stub("java/io/InputStream");
        ObjRef ref = v.heap().alloc_object(k, 0);
        // No backing data — read() returns -1 (EOF) via existing default.
        f.push_ref(ref);
    };
    vm.register_noop("javax/microedition/io/InputConnection",
        "openInputStream", "()Ljava/io/InputStream;",
        "no real connection; returns empty (EOF) stream",
        stub_input_stream);
    vm.register_noop("javax/microedition/io/InputConnection",
        "openDataInputStream", "()Ljava/io/DataInputStream;",
        "no real connection; returns empty (EOF) DataInputStream",
        [](VM& v, Frame& f, std::span<Slot>) {
            ClassDef* k = v.loader().find_or_stub("java/io/DataInputStream");
            f.push_ref(v.heap().alloc_object(k, 0));
        });

    auto stub_output_stream = [](VM& v, Frame& f, std::span<Slot>) {
        ClassDef* k = v.loader().find_or_stub("java/io/OutputStream");
        f.push_ref(v.heap().alloc_object(k, 0));
    };
    vm.register_noop("javax/microedition/io/OutputConnection",
        "openOutputStream", "()Ljava/io/OutputStream;",
        "no real connection; returns sink OutputStream that swallows writes",
        stub_output_stream);
    vm.register_noop("javax/microedition/io/OutputConnection",
        "openDataOutputStream", "()Ljava/io/DataOutputStream;",
        "no real connection; returns sink DataOutputStream",
        [](VM& v, Frame& f, std::span<Slot>) {
            ClassDef* k = v.loader().find_or_stub("java/io/DataOutputStream");
            f.push_ref(v.heap().alloc_object(k, 0));
        });

    // ContentConnection adds getType/getLength/getEncoding on top.
    vm.register_noop("javax/microedition/io/ContentConnection",
        "getType", "()Ljava/lang/String;",
        "no real content; null content-type",
        [](VM&, Frame& f, std::span<Slot>) { f.push_ref(NULL_REF); });
    vm.register_noop("javax/microedition/io/ContentConnection",
        "getLength", "()J",
        "no real content; length unknown",
        [](VM&, Frame& f, std::span<Slot>) { f.push_long(-1); });
    vm.register_noop("javax/microedition/io/ContentConnection",
        "getEncoding", "()Ljava/lang/String;",
        "no real content; null encoding",
        [](VM&, Frame& f, std::span<Slot>) { f.push_ref(NULL_REF); });

    // StreamConnection inherits both Input and Output. The interface itself
    // has no own methods — coverage above suffices. Same for
    // StreamConnectionNotifier (server-side) — games using it would block
    // forever waiting for a connection, but we just satisfy the type lookup.

    // Fake HttpConnection methods.
    vm.register_stub("javax/microedition/io/HttpConnection",
        "setRequestMethod", "(Ljava/lang/String;)V",
        "no HTTP backend; method silently discarded",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_stub("javax/microedition/io/HttpConnection",
        "setRequestProperty", "(Ljava/lang/String;Ljava/lang/String;)V",
        "no HTTP backend; headers silently discarded",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("javax/microedition/io/HttpConnection",
        "getResponseCode", "()I",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(200); });
    vm.register_native("javax/microedition/io/HttpConnection",
        "getResponseMessage", "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot>) { f.push_ref(v.new_string("OK")); });
    vm.register_native("javax/microedition/io/HttpConnection",
        "getHeaderField", "(Ljava/lang/String;)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string name = v.string_value(args[1].as_ref());
            // Match freej2me-plus's vserv-bypass values.
            if (name == "location" || name == "Location")
                f.push_ref(v.new_string("vserv:"));
            else if (name == "X-VSERV-CONTEXT")
                f.push_ref(v.new_string("asd"));
            else
                f.push_ref(NULL_REF);
        });
    vm.register_native("javax/microedition/io/HttpConnection",
        "getLength", "()J",
        [](VM&, Frame& f, std::span<Slot>) { f.push_long(0); });
    vm.register_native("javax/microedition/io/HttpConnection",
        "getHeaderFieldKey", "(I)Ljava/lang/String;",
        [](VM&, Frame& f, std::span<Slot>) { f.push_ref(NULL_REF); });
    vm.register_native("javax/microedition/io/HttpConnection",
        "getHeaderField", "(I)Ljava/lang/String;",
        [](VM&, Frame& f, std::span<Slot>) { f.push_ref(NULL_REF); });
    vm.register_native("javax/microedition/io/HttpConnection",
        "getType", "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot>) {
            f.push_ref(v.new_string("text/html"));
        });
    vm.register_native("javax/microedition/io/HttpConnection",
        "getRequestMethod", "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot>) {
            f.push_ref(v.new_string("GET"));
        });
    vm.register_native("javax/microedition/io/HttpConnection",
        "getURL", "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot>) {
            f.push_ref(v.new_string(""));
        });

    // HttpConnection inherits InputConnection / OutputConnection / Stream
    // openInput/openOutput methods. Methodref counts on HttpConnection for
    // ~1100 JARs combined.
    vm.register_noop("javax/microedition/io/HttpConnection",
        "openInputStream", "()Ljava/io/InputStream;",
        "fake HTTP — empty (EOF) input stream",
        [](VM& v, Frame& f, std::span<Slot>) {
            ClassDef* k = v.loader().find_or_stub("java/io/InputStream");
            f.push_ref(v.heap().alloc_object(k, 0));
        });
    vm.register_noop("javax/microedition/io/HttpConnection",
        "openDataInputStream", "()Ljava/io/DataInputStream;",
        "fake HTTP — empty (EOF) DataInputStream",
        [](VM& v, Frame& f, std::span<Slot>) {
            ClassDef* k = v.loader().find_or_stub("java/io/DataInputStream");
            f.push_ref(v.heap().alloc_object(k, 0));
        });
    vm.register_noop("javax/microedition/io/HttpConnection",
        "openOutputStream", "()Ljava/io/OutputStream;",
        "fake HTTP — sink OutputStream",
        [](VM& v, Frame& f, std::span<Slot>) {
            ClassDef* k = v.loader().find_or_stub("java/io/OutputStream");
            f.push_ref(v.heap().alloc_object(k, 0));
        });
    vm.register_noop("javax/microedition/io/HttpConnection",
        "openDataOutputStream", "()Ljava/io/DataOutputStream;",
        "fake HTTP — sink DataOutputStream",
        [](VM& v, Frame& f, std::span<Slot>) {
            ClassDef* k = v.loader().find_or_stub("java/io/DataOutputStream");
            f.push_ref(v.heap().alloc_object(k, 0));
        });

    // ── javax.wireless.messaging (WMA / JSR-120): fake SMS ─────────────
    // Trial-gated feature-phone games (KimCuong2, Vietnamese / Southeast
    // Asian titles) send a premium SMS to a short code to "register" and
    // unlock the full game. No real network — we just pretend every
    // newMessage→send round-trip succeeded. The game reads "SMS sent
    // successfully" and proceeds into gameplay. getAddress() returns the
    // sender's own "phone number" so round-trip reply games also work.
    auto new_fake_message = [](VM& v, Frame& f, std::span<Slot>) {
        ClassDef* tm = v.loader().find_or_stub(
            "javax/wireless/messaging/TextMessage");
        f.push_ref(v.heap().alloc_object(tm, 0));
    };
    vm.register_native("javax/wireless/messaging/MessageConnection",
        "newMessage", "(Ljava/lang/String;)Ljavax/wireless/messaging/Message;",
        new_fake_message);
    vm.register_native("javax/wireless/messaging/MessageConnection",
        "newMessage", "(Ljava/lang/String;Ljava/lang/String;)Ljavax/wireless/messaging/Message;",
        new_fake_message);
    vm.register_native("javax/wireless/messaging/MessageConnection",
        "send", "(Ljavax/wireless/messaging/Message;)V",
        [](VM&, Frame&, std::span<Slot>) {
            fprintf(stderr, "[net] MessageConnection.send → pretended success\n");
        });
    vm.register_native("javax/wireless/messaging/MessageConnection",
        "numberOfSegments", "(Ljavax/wireless/messaging/Message;)I",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(1); });
    vm.register_stub("javax/wireless/messaging/MessageConnection",
        "close", "()V",
        "no SMS backend; nothing to close",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_stub("javax/wireless/messaging/MessageConnection",
        "setMessageListener", "(Ljavax/wireless/messaging/MessageListener;)V",
        "no SMS backend; listener never fires",
        [](VM&, Frame&, std::span<Slot>) {});
    // Message / TextMessage setters + getters (enough to round-trip).
    vm.register_stub("javax/wireless/messaging/TextMessage",
        "setPayloadText", "(Ljava/lang/String;)V",
        "no SMS backend; payload discarded",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("javax/wireless/messaging/TextMessage",
        "getPayloadText", "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot>) { f.push_ref(v.new_string("")); });
    vm.register_stub("javax/wireless/messaging/Message",
        "setAddress", "(Ljava/lang/String;)V",
        "no SMS backend; address discarded",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("javax/wireless/messaging/Message",
        "getAddress", "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot>) { f.push_ref(v.new_string("sms://0")); });
    vm.register_native("javax/wireless/messaging/Message",
        "getTimestamp", "()Ljava/util/Date;",
        [](VM&, Frame& f, std::span<Slot>) { f.push_ref(NULL_REF); });
    vm.register_native("javax/microedition/io/HttpConnection",
        "openInputStream", "()Ljava/io/InputStream;",
        [](VM& v, Frame& f, std::span<Slot>) {
            // Return an empty InputStream
            ClassDef* isKlass = v.loader().find_or_stub("java/io/InputStream");
            ObjRef ref = v.heap().alloc_object(isKlass, 0);
            // Note: g_streams entry not added → reads return -1 (EOF)
            f.push_ref(ref);
        });
    vm.register_native("javax/microedition/io/HttpConnection",
        "openOutputStream", "()Ljava/io/OutputStream;",
        [](VM& v, Frame& f, std::span<Slot>) {
            ClassDef* osKlass = v.loader().find_or_stub("java/io/OutputStream");
            f.push_ref(v.heap().alloc_object(osKlass, 0));
        });
    vm.register_stub("javax/microedition/io/HttpConnection",
        "close", "()V",
        "no HTTP backend; nothing to close",
        [](VM&, Frame&, std::span<Slot>) {});
    // Spec-correct fallbacks for the OutputStream array writes. Per
    // java.io.OutputStream Javadoc:
    //   write(byte[] b)              → write(b, 0, b.length)
    //   write(byte[] b, off, len)    → loop write((int) b[off+i])
    // Subclasses commonly override only write(int), so without this
    // forwarding any saved-game / log path that called the array form
    // silently dropped its bytes. FillGap so a BIOS-provided impl wins.
    vm.register_fallback("java/io/OutputStream",
        "write", "([B)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            ObjRef self = args[0].as_ref();
            ObjRef arr_ref = args[1].as_ref();
            HeapObject* arr = v.heap().deref(arr_ref);
            if (!arr) return;
            int32_t len = arr->array_length();
            HeapObject* selfObj = v.heap().deref(self);
            if (!selfObj || !selfObj->klass) return;
            MethodDef* m3 = selfObj->klass->resolve_virtual("write", "([BII)V");
            if (!m3) return;
            v.invoke(m3, selfObj->klass, std::vector<Slot>{
                Slot::from_ref(self),
                Slot::from_ref(arr_ref),
                Slot::from_int(0),
                Slot::from_int(len),
            });
        });
    vm.register_fallback("java/io/OutputStream",
        "write", "([BII)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            ObjRef self = args[0].as_ref();
            ObjRef arr_ref = args[1].as_ref();
            int32_t off = args[2].as_int();
            int32_t len = args[3].as_int();
            HeapObject* arr = v.heap().deref(arr_ref);
            if (!arr) return;
            int32_t alen = arr->array_length();
            if (off < 0 || len < 0 || off > alen - len) return;  // bounds
            HeapObject* selfObj = v.heap().deref(self);
            if (!selfObj || !selfObj->klass) return;
            MethodDef* m1 = selfObj->klass->resolve_virtual("write", "(I)V");
            if (!m1) return;
            const uint8_t* bytes = arr->array_bytes();
            for (int32_t i = 0; i < len; ++i) {
                v.invoke(m1, selfObj->klass, std::vector<Slot>{
                    Slot::from_ref(self),
                    Slot::from_int((int32_t)bytes[off + i]),
                });
            }
        });
    vm.register_noop("java/io/OutputStream",
        "flush", "()V",
        "abstract base; spec allows no-op",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("java/io/OutputStream",
        "close", "()V",
        "abstract base; spec allows no-op",
        [](VM&, Frame&, std::span<Slot>) {});

    // ── String.toString() ──────────────────────────────────────────────────────
    vm.register_native("java/lang/String", "toString", "()Ljava/lang/String;",
        [](VM&, Frame& f, std::span<Slot> args) {
            f.push_ref(args[0].as_ref());  // return this
        });

    // ── javax.microedition.m3g (JSR-184): minimal stub singleton ────────────
    // Bejeweled 3 and New Bejeweled Twist call Graphics3D.getInstance() during
    // their loading phase and decide "3D is unavailable" only if it returns
    // null. Without M3G, returning null here parks the game on an empty
    // loading screen. Returning a sentinel object makes the game proceed with
    // its 2D fallback path. Methods the game then calls on the sentinel
    // (setCamera, setViewport, render, bindTarget, releaseTarget, ...) are
    // registered as no-ops so invokevirtual doesn't fall through to the
    // auto-stub path and spam logs. This isn't real M3G rendering — it's
    // "pretend 3D is there but do nothing" so the 2D path can execute.
    vm.register_native("javax/microedition/m3g/Graphics3D",
        "getInstance", "()Ljavax/microedition/m3g/Graphics3D;",
        [](VM& v, Frame& f, std::span<Slot>) {
            static ObjRef g3d = NULL_REF;
            if (g3d == NULL_REF) {
                ClassDef* k = v.loader().find_or_stub("javax/microedition/m3g/Graphics3D");
                g3d = v.heap().alloc_object(k, 0);
            }
            f.push_ref(g3d);
        });
    for (const auto& sig : {
        "bindTarget(Ljava/lang/Object;)V",
        "bindTarget(Ljava/lang/Object;ZI)V",
        "releaseTarget()V",
        "setCamera(Ljavax/microedition/m3g/Camera;Ljavax/microedition/m3g/Transform;)V",
        "setViewport(IIII)V",
        "clear(Ljavax/microedition/m3g/Background;)V",
        "render(Ljavax/microedition/m3g/World;)V",
        "render(Ljavax/microedition/m3g/Node;Ljavax/microedition/m3g/Transform;)V",
        "render(Ljavax/microedition/m3g/VertexBuffer;Ljavax/microedition/m3g/IndexBuffer;Ljavax/microedition/m3g/Appearance;Ljavax/microedition/m3g/Transform;)V",
        "setLight(ILjavax/microedition/m3g/Light;Ljavax/microedition/m3g/Transform;)I",
        "resetLights()V",
        "getHints()I",
        "setHints(I)V",
    }) {
        std::string s(sig);
        auto paren = s.find('(');
        std::string name = s.substr(0, paren);
        std::string desc = s.substr(paren);
        vm.register_native("javax/microedition/m3g/Graphics3D", name, desc,
            [desc](VM&, Frame& f, std::span<Slot>) {
                // Return default value by descriptor return type.
                char r = desc[desc.find(')') + 1];
                switch (r) {
                    case 'I': case 'Z': case 'S': case 'B': case 'C':
                        f.push_int(0); break;
                    case 'J': f.push_long(0); break;
                    case 'F': f.push_float(0.0f); break;
                    case 'D': f.push_double(0.0); break;
                    case 'L': case '[': f.push_ref(NULL_REF); break;
                    default: break;  // V
                }
            });
    }
    // Minimal constructors so `new Camera()`, `new Transform()`, etc. don't
    // NPE before their setters get called. The game's 2D fallback usually
    // short-circuits before using these, but we log-clean anyway.
    for (const char* klass : {
        "javax/microedition/m3g/Camera",
        "javax/microedition/m3g/Transform",
        "javax/microedition/m3g/Background",
        "javax/microedition/m3g/World",
        "javax/microedition/m3g/Light",
        "javax/microedition/m3g/Appearance",
    }) {
        vm.register_stub(klass, "<init>", "()V",
            "M3G class constructed but pipeline not implemented",
            [](VM&, Frame&, std::span<Slot>) {});
    }

    // ── java.util.Date / Calendar ────────────────────────────────────────────
    // Per-instance millis state so set→get roundtrips work (challenge-of-the
    // -day timers, expiration checks, leaderboard timestamps).
    static auto wall_now_ms = []() -> int64_t {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        return int64_t(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
    };
    static std::unordered_map<ObjRef, int64_t> g_date_ms;
    static std::unordered_map<ObjRef, int64_t> g_cal_ms;

    vm.register_native("java/util/Date", "<init>", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_date_ms[args[0].as_ref()] = wall_now_ms();
        });
    vm.register_native("java/util/Date", "<init>", "(J)V",
        [](VM&, Frame&, std::span<Slot> args) {
            Slot2 s; s.lo = args[1].raw; s.hi = args[2].raw;
            g_date_ms[args[0].as_ref()] = s.as_long();
        });
    vm.register_native("java/util/Date", "getTime", "()J",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_date_ms.find(args[0].as_ref());
            f.push_long(it != g_date_ms.end() ? it->second : wall_now_ms());
        });
    vm.register_native("java/util/Date", "setTime", "(J)V",
        [](VM&, Frame&, std::span<Slot> args) {
            Slot2 s; s.lo = args[1].raw; s.hi = args[2].raw;
            g_date_ms[args[0].as_ref()] = s.as_long();
        });

    vm.register_native("java/util/Calendar", "getInstance",
        "()Ljava/util/Calendar;",
        [](VM& v, Frame& f, std::span<Slot>) {
            ObjRef c = v.new_object(v.loader().find_or_stub("java/util/Calendar"));
            g_cal_ms[c] = wall_now_ms();
            f.push_ref(c);
        });
    vm.register_native("java/util/Calendar", "setTime",
        "(Ljava/util/Date;)V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto it = g_date_ms.find(args[1].as_ref());
            g_cal_ms[args[0].as_ref()] = it != g_date_ms.end() ? it->second : wall_now_ms();
        });
    vm.register_native("java/util/Calendar", "getTime",
        "()Ljava/util/Date;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            ClassDef* dk = v.loader().find_or_stub("java/util/Date");
            ObjRef d = v.heap().alloc_object(dk, 0);
            auto it = g_cal_ms.find(args[0].as_ref());
            g_date_ms[d] = it != g_cal_ms.end() ? it->second : wall_now_ms();
            f.push_ref(d);
        });
    vm.register_native("java/util/Calendar", "setTimeInMillis", "(J)V",
        [](VM&, Frame&, std::span<Slot> args) {
            Slot2 s; s.lo = args[1].raw; s.hi = args[2].raw;
            g_cal_ms[args[0].as_ref()] = s.as_long();
        });
    vm.register_native("java/util/Calendar", "getTimeInMillis", "()J",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_cal_ms.find(args[0].as_ref());
            f.push_long(it != g_cal_ms.end() ? it->second : wall_now_ms());
        });
    vm.register_native("java/util/Calendar", "get", "(I)I",
        [](VM&, Frame& f, std::span<Slot> args) {
            // Field IDs: YEAR=1, MONTH=2, DAY_OF_MONTH=5, DAY_OF_WEEK=7,
            // HOUR_OF_DAY=11, MINUTE=12, SECOND=13
            auto it = g_cal_ms.find(args[0].as_ref());
            int64_t ms = it != g_cal_ms.end() ? it->second : wall_now_ms();
            time_t s = (time_t)(ms / 1000);
            struct tm* t = localtime(&s);
            int field = args[1].as_int();
            int val = 0;
            switch (field) {
                case 1:  val = t->tm_year + 1900; break;
                case 2:  val = t->tm_mon;         break;
                case 5:  val = t->tm_mday;        break;
                case 7:  val = t->tm_wday + 1;    break;
                case 11: val = t->tm_hour;        break;
                case 12: val = t->tm_min;         break;
                case 13: val = t->tm_sec;         break;
            }
            f.push_int(val);
        });

    // ── java.util.Random ──────────────────────────────────────────────────────

    vm.register_fallback("java/util/Random", "<init>", "()V",
        [](VM&, Frame&, std::span<Slot>) {
            srand(vclock::enabled ? static_cast<unsigned>(vclock::now)
                                  : static_cast<unsigned>(time(nullptr)));
        });
    vm.register_fallback("java/util/Random", "<init>", "(J)V",
        [](VM&, Frame&, std::span<Slot> args) {
            // args[0]=this, args[1]=lo word of seed, args[2]=hi word of seed
            Slot2 s; s.lo = args[1].raw; s.hi = args[2].raw;
            srand(static_cast<unsigned>(s.as_long() & 0xFFFFFFFF));
        });
    vm.register_fallback("java/util/Random", "nextInt", "(I)I",
        [](VM&, Frame& f, std::span<Slot> args) {
            int32_t b = args[1].as_int();
            f.push_int(b > 0 ? rand() % b : 0);
        });
    vm.register_fallback("java/util/Random", "nextInt", "()I",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(rand()); });

    // ── javax.microedition.midlet.MIDlet ─────────────────────────────────────

    vm.register_noop("javax/microedition/midlet/MIDlet", "<init>", "()V",
        "no MIDlet-level fields to init",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("javax/microedition/midlet/MIDlet",
        "getAppProperty", "(Ljava/lang/String;)Ljava/lang/String;",
        [&jar](VM& v, Frame& f, std::span<Slot> args) {
            std::string key = v.string_value(args[1].as_ref());
            // Read from JAR's MANIFEST.MF
            static std::unordered_map<std::string, std::string> manifest;
            static bool loaded = false;
            if (!loaded) {
                loaded = true;
                if (jar.has("META-INF/MANIFEST.MF")) {
                    const auto& data = jar.get("META-INF/MANIFEST.MF");
                    std::string mf(data.begin(), data.end());
                    // Simple parse: key: value per line
                    size_t pos = 0;
                    while (pos < mf.size()) {
                        size_t eol = mf.find_first_of("\r\n", pos);
                        if (eol == std::string::npos) eol = mf.size();
                        std::string line = mf.substr(pos, eol - pos);
                        size_t colon = line.find(':');
                        if (colon != std::string::npos) {
                            std::string k = line.substr(0, colon);
                            std::string val = line.substr(colon + 1);
                            // Trim leading space
                            while (!val.empty() && (val[0] == ' ' || val[0] == '\t'))
                                val.erase(0, 1);
                            manifest[k] = val;
                        }
                        pos = eol;
                        while (pos < mf.size() && (mf[pos] == '\r' || mf[pos] == '\n')) ++pos;
                    }
                }
            }
            auto it = manifest.find(key);
            if (it != manifest.end()) {
                f.push_ref(v.new_string(it->second));
            } else {
                f.push_ref(NULL_REF);
            }
        });
    vm.register_native("javax/microedition/midlet/MIDlet",
        "notifyDestroyed", "()V",
        [](VM&, Frame&, std::span<Slot>) {
            fprintf(stderr, "[midlet] notifyDestroyed() called\n");
            throw QuitRequest{};
        });

    // Lifecycle signal to the AMS that the MIDlet has paused itself. Spec
    // permits the runtime to do nothing; we don't model pause state yet.
    vm.register_noop("javax/microedition/midlet/MIDlet",
        "notifyPaused", "()V",
        "AMS pause lifecycle not modelled",
        [](VM&, Frame&, std::span<Slot>) {});

    // Spec: returns false if the platform can't handle the URL. We don't
    // support opening URLs, making calls, launching other MIDlets, etc.
    vm.register_noop("javax/microedition/midlet/MIDlet",
        "platformRequest", "(Ljava/lang/String;)Z",
        "no external URL/dial handler — false is the spec-legal answer",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(0); });

    vm.register_noop("javax/microedition/midlet/MIDlet",
        "resumeRequest", "()V",
        "no paused-state tracking, nothing to resume",
        [](VM&, Frame&, std::span<Slot>) {});

    // Controllable is the superinterface of Player. getControl(name) returns
    // null when the named control isn't available — spec-legal, and lets
    // games fall through to unguarded-feature paths.
    vm.register_noop("javax/microedition/media/Controllable",
        "getControl", "(Ljava/lang/String;)Ljavax/microedition/media/Control;",
        "no Controllable-interface control lookup; null = no such control",
        [](VM&, Frame& f, std::span<Slot>) { f.push_ref(NULL_REF); });

    // ── javax.microedition.lcdui.Display ──────────────────────────────────────

    vm.register_native("javax/microedition/lcdui/Display",
        "getDisplay",
        "(Ljavax/microedition/midlet/MIDlet;)Ljavax/microedition/lcdui/Display;",
        [](VM& v, Frame& f, std::span<Slot>) {
            f.push_ref(v.new_object(
                v.loader().find_or_stub("javax/microedition/lcdui/Display")));
        });
    vm.register_native("javax/microedition/lcdui/Display",
        "isColor", "()Z",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(1); });

    // Orientation hints — Nokia/Samsung extensions some games query to decide
    // between portrait/landscape asset paths. Always report portrait (0) unless
    // the screen is wider than tall (which our default 240x320 is not).
    auto report_portrait = [](VM&, Frame& f, std::span<Slot>) {
        extern int g_screen_w, g_screen_h;
        // 0=portrait-up, 90=landscape-CW, 180=portrait-down, 270=landscape-CCW
        f.push_int(g_screen_w > g_screen_h ? 90 : 0);
    };
    vm.register_native("javax/microedition/lcdui/Display",
        "getOrientation", "()I", report_portrait);
    vm.register_native("com/nokia/mid/ui/DeviceControl",
        "getOrientation", "()I", report_portrait);
    vm.register_native("com/nokia/mid/ui/orientation/Orientation",
        "getOrientation", "()I", report_portrait);
    vm.register_native("javax/microedition/lcdui/Display",
        "vibrate", "(I)Z",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(0); });
    vm.register_native("javax/microedition/lcdui/Display",
        "flashBacklight", "(I)Z",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(0); });
    vm.register_native("javax/microedition/lcdui/Display",
        "numColors", "()I",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(65536); });
    vm.register_native("javax/microedition/lcdui/Display",
        "numAlphaLevels", "()I",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(256); });

    vm.register_native("javax/microedition/lcdui/Display",
        "getCurrent", "()Ljavax/microedition/lcdui/Displayable;",
        [](VM&, Frame& f, std::span<Slot>) {
            extern ObjRef g_current_displayable;
            if (std::getenv("J2ME_TRACE_DISP")) {
                static ObjRef last = (ObjRef)-1;
                if (g_current_displayable != last) {
                    last = g_current_displayable;
                    std::fprintf(stderr, "[disp] getCurrent -> %u\n",
                                 (unsigned)g_current_displayable);
                }
            }
            f.push_ref(g_current_displayable);
        });

    // Alert variant: games with an optional Alert dialog. We don't render
    // Alerts visually; instead print the text so users see "Game saved",
    // "Are you sure?" etc, then route to the underlying Displayable.
    vm.register_native("javax/microedition/lcdui/Display",
        "setCurrent",
        "(Ljavax/microedition/lcdui/Alert;Ljavax/microedition/lcdui/Displayable;)V",
        [](VM& v, Frame& f, std::span<Slot> args) {
            (void)f;
            ObjRef alert_ref = args[1].as_ref();
            auto it = g_alerts.find(alert_ref);
            if (it != g_alerts.end()) {
                fprintf(stderr, "[alert] %s%s%s\n",
                    it->second.title.c_str(),
                    it->second.title.empty() || it->second.text.empty() ? "" : ": ",
                    it->second.text.c_str());
            }
            // args: this, alert, nextDisplayable  → forward the 2nd.
            MethodDef* base = v.loader().find("javax/microedition/lcdui/Display")
                               ->find_method("setCurrent",
                                   "(Ljavax/microedition/lcdui/Displayable;)V");
            if (!base) return;
            Slot fwd[2] = { args[0], args[2] };
            v.invoke(base, base->owner, std::span<const Slot>(fwd, 2));
        });

    vm.register_native("javax/microedition/lcdui/Display",
        "setCurrent", "(Ljavax/microedition/lcdui/Displayable;)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            ObjRef displayable = args[1].as_ref();
            if (displayable == NULL_REF) return;

            // Check if this is a List — if so, run an interactive menu loop.
            // PhoneME-style rendering: left-aligned rows, marker column for
            // EXCLUSIVE/MULTIPLE, full-width inverted highlight, edge scroll
            // arrows, and a softbar that routes BACK/EXIT to the left button
            // and the SELECT/OK command to the right button.
            auto lit = g_lists.find(displayable);
            if (lit != g_lists.end()) {
                ListData& ld = lit->second;
                Display& d = Display::instance();
                if (!d.is_open()) d.open(g_screen_w, g_screen_h);

                // MIDP Command types (Command.SCREEN=1, BACK=2, CANCEL=3,
                // OK=4, HELP=5, STOP=6, EXIT=7, ITEM=8).
                auto cmd_type = [](ObjRef r) -> int {
                    auto it = g_command_info.find(r);
                    return it == g_command_info.end() ? 0 : it->second.type;
                };
                auto cmd_label = [&](ObjRef r) -> std::string {
                    auto it = g_command_info.find(r);
                    if (it == g_command_info.end() || it->second.label == NULL_REF)
                        return "";
                    return v.string_value(it->second.label);
                };

                // Resolve listener: List-specific override wins, else the
                // generic Displayable map.
                auto resolve_listener = [&]() -> ObjRef {
                    if (ld.command_listener != NULL_REF) return ld.command_listener;
                    auto clit = g_command_listeners.find(displayable);
                    return (clit != g_command_listeners.end()) ? clit->second : NULL_REF;
                };

                // Pick left/right softkey commands. Left prefers BACK then
                // EXIT/CANCEL/STOP. Right gets the first OK/SCREEN/ITEM, or
                // List.SELECT_COMMAND for IMPLICIT lists.
                auto pick_softkeys = [&](ObjRef& left_out, ObjRef& right_out,
                                         std::string& left_label,
                                         std::string& right_label) {
                    left_out = right_out = NULL_REF;
                    auto cit = g_commands.find(displayable);
                    std::vector<ObjRef> cmds;
                    if (cit != g_commands.end()) cmds = cit->second;
                    // First pass: find best BACK-ish for left.
                    int left_rank = 99;
                    for (ObjRef c : cmds) {
                        int t = cmd_type(c);
                        int r = (t == 2 ? 0 : t == 7 ? 1 : t == 3 ? 2 : t == 6 ? 3 : 99);
                        if (r < left_rank) { left_rank = r; left_out = c; }
                    }
                    // Second pass: first OK/SCREEN/ITEM for right.
                    for (ObjRef c : cmds) {
                        if (c == left_out) continue;
                        int t = cmd_type(c);
                        if (t == 1 || t == 4 || t == 8) { right_out = c; break; }
                    }
                    // IMPLICIT list with no explicit OK-ish: use SELECT_COMMAND.
                    if (right_out == NULL_REF && ld.type == 3 /*IMPLICIT*/
                        && ld.select_command != NULL_REF)
                        right_out = ld.select_command;
                    // Fall back to any non-left command on the right.
                    if (right_out == NULL_REF) {
                        for (ObjRef c : cmds)
                            if (c != left_out) { right_out = c; break; }
                    }
                    left_label  = (left_out  != NULL_REF) ? cmd_label(left_out)  : "";
                    right_label = (right_out != NULL_REF) ? cmd_label(right_out) : "";
                };

                auto fire_command = [&](ObjRef cmd) {
                    if (cmd == NULL_REF) return;
                    ObjRef listener = resolve_listener();
                    if (listener == NULL_REF) return;
                    HeapObject* lobj = v.heap().deref(listener);
                    if (!lobj || !lobj->klass) return;
                    MethodDef* ca = lobj->klass->resolve_virtual(
                        "commandAction",
                        "(Ljavax/microedition/lcdui/Command;"
                        "Ljavax/microedition/lcdui/Displayable;)V");
                    if (!ca) return;
                    try {
                        v.invoke(ca, lobj->klass, {
                            Slot::from_ref(listener),
                            Slot::from_ref(cmd),
                            Slot::from_ref(displayable)
                        });
                    } catch (const QuitRequest&) { throw; }
                    catch (...) {}
                };

                int scroll_top = 0;  // index of first visible row

                while (true) {
                    SDL_Surface* scr = d.screen();
                    int sw = scr->w, sh = scr->h;
                    uint32_t bgColor   = SDL_MapRGBA(scr->format, 0xF4, 0xF4, 0xF4, 255);
                    uint32_t titleBg   = SDL_MapRGBA(scr->format, 0x33, 0x55, 0x88, 255);
                    uint32_t textColor = SDL_MapRGBA(scr->format, 0x10, 0x10, 0x10, 255);
                    uint32_t lineColor = SDL_MapRGBA(scr->format, 0x88, 0x88, 0x88, 255);
                    uint32_t hlColor   = SDL_MapRGBA(scr->format, 0x33, 0x55, 0x88, 255);
                    SDL_Color textSDL  = {0x10, 0x10, 0x10, 255};
                    SDL_Color titleSDL = {0xFF, 0xFF, 0xFF, 255};
                    SDL_Color hlSDL    = {0xFF, 0xFF, 0xFF, 255};

                    SDL_FillRect(scr, nullptr, bgColor);

                    TTF_Font* titleFont = get_ttf_font(12, true);
                    TTF_Font* itemFont  = get_ttf_font(12, false);
                    TTF_Font* cmdFont   = get_ttf_font(10, true);
                    int titleH  = titleFont ? TTF_FontHeight(titleFont) + 6 : 22;
                    int itemH   = itemFont  ? TTF_FontHeight(itemFont) + 6  : 20;
                    int cmdBarH = cmdFont   ? TTF_FontHeight(cmdFont) + 6   : 18;

                    // Title bar — solid colored band, white text centered.
                    { SDL_Rect tb = {0, 0, sw, titleH}; SDL_FillRect(scr, &tb, titleBg); }
                    if (titleFont && !ld.title.empty()) {
                        SDL_Surface* ts = TTF_RenderUTF8_Blended(titleFont, ld.title.c_str(), titleSDL);
                        if (ts) {
                            SDL_Rect dr = {(sw - ts->w) / 2,
                                           (titleH - ts->h) / 2, ts->w, ts->h};
                            SDL_BlitSurface(ts, nullptr, scr, &dr);
                            SDL_FreeSurface(ts);
                        }
                    }

                    // Bottom softbar layout.
                    int barY = sh - cmdBarH;
                    { SDL_Rect l = {0, barY, sw, 1}; SDL_FillRect(scr, &l, lineColor); }

                    // Items area between title and softbar.
                    int itemsY      = titleH + 2;
                    int itemsAvail  = barY - itemsY - 2;
                    int rowsVisible = (itemH > 0) ? std::max(1, itemsAvail / itemH) : 1;
                    int total       = (int)ld.items.size();

                    // Keep cursor on screen.
                    if (ld.selected < 0) ld.selected = 0;
                    if (ld.selected >= total) ld.selected = std::max(0, total - 1);
                    if (ld.selected < scroll_top) scroll_top = ld.selected;
                    if (ld.selected >= scroll_top + rowsVisible)
                        scroll_top = ld.selected - rowsVisible + 1;
                    if (scroll_top < 0) scroll_top = 0;

                    // Marker column for EXCLUSIVE (1) / MULTIPLE (2);
                    // IMPLICIT (3) has no marker — full-width highlight only.
                    int markerW = (ld.type == 1 || ld.type == 2) ? 18 : 6;
                    int textPadL = markerW;
                    int textPadR = 6;

                    if (itemFont) {
                        int last = std::min(total, scroll_top + rowsVisible);
                        for (int i = scroll_top; i < last; ++i) {
                            bool sel = (i == ld.selected);
                            int y = itemsY + (i - scroll_top) * itemH;
                            if (sel) {
                                SDL_Rect hl = {0, y, sw, itemH};
                                SDL_FillRect(scr, &hl, hlColor);
                            }
                            // EXCLUSIVE radio / MULTIPLE checkbox
                            if (ld.type == 1 || ld.type == 2) {
                                int mx = 4, my = y + (itemH - 10) / 2;
                                uint32_t mc = sel ? hlSDL.r << 16 | hlSDL.g << 8 | hlSDL.b
                                                  : 0x101010;
                                (void)mc;
                                uint32_t markerColor =
                                    SDL_MapRGBA(scr->format,
                                                sel ? 0xFF : 0x10,
                                                sel ? 0xFF : 0x10,
                                                sel ? 0xFF : 0x10, 255);
                                if (ld.type == 2) {
                                    // checkbox outline
                                    SDL_Rect top    = {mx, my, 10, 1};
                                    SDL_Rect bot    = {mx, my + 9, 10, 1};
                                    SDL_Rect lft    = {mx, my, 1, 10};
                                    SDL_Rect rgt    = {mx + 9, my, 1, 10};
                                    SDL_FillRect(scr, &top, markerColor);
                                    SDL_FillRect(scr, &bot, markerColor);
                                    SDL_FillRect(scr, &lft, markerColor);
                                    SDL_FillRect(scr, &rgt, markerColor);
                                } else {
                                    // EXCLUSIVE: simple square outline as
                                    // radio approximation (no per-pixel arc
                                    // primitive in SDL2 base).
                                    SDL_Rect outline = {mx, my, 10, 10};
                                    SDL_FillRect(scr, &outline, markerColor);
                                    SDL_Rect inset = {mx + 1, my + 1, 8, 8};
                                    SDL_FillRect(scr, &inset, sel ? hlColor : bgColor);
                                }
                                bool checked = (i < (int)ld.items.size() &&
                                                i == ld.selected /*single-select fallback*/);
                                if (ld.type == 2 || ld.type == 1) {
                                    if (checked) {
                                        SDL_Rect fill = {mx + 3, my + 3, 4, 4};
                                        SDL_FillRect(scr, &fill, markerColor);
                                    }
                                }
                            }
                            SDL_Surface* is = TTF_RenderUTF8_Blended(
                                itemFont, ld.items[i].text.c_str(),
                                sel ? hlSDL : textSDL);
                            if (is) {
                                SDL_Rect dr = {textPadL,
                                               y + (itemH - is->h) / 2, is->w, is->h};
                                // Clip to row width.
                                SDL_Rect clip = {textPadL, y, sw - textPadL - textPadR, itemH};
                                SDL_SetClipRect(scr, &clip);
                                SDL_BlitSurface(is, nullptr, scr, &dr);
                                SDL_SetClipRect(scr, nullptr);
                                SDL_FreeSurface(is);
                            }
                        }
                    }

                    // Scroll arrow indicators (top/bottom edges of items area).
                    if (scroll_top > 0) {
                        // up arrow ▲
                        for (int row = 0; row < 4; ++row) {
                            int w = row * 2 + 1;
                            SDL_Rect r = {(sw - w) / 2, itemsY + row, w, 1};
                            SDL_FillRect(scr, &r, lineColor);
                        }
                    }
                    if (scroll_top + rowsVisible < total) {
                        // down arrow ▼
                        for (int row = 0; row < 4; ++row) {
                            int w = (3 - row) * 2 + 1;
                            SDL_Rect r = {(sw - w) / 2, barY - 5 + row, w, 1};
                            SDL_FillRect(scr, &r, lineColor);
                        }
                    }

                    // Softbar text. PhoneME-style:
                    //   left  = BACK/EXIT/CANCEL/STOP if any, else blank
                    //   right = first OK/SCREEN/ITEM, else SELECT_COMMAND for IMPLICIT
                    ObjRef left_cmd, right_cmd;
                    std::string left_label, right_label;
                    pick_softkeys(left_cmd, right_cmd, left_label, right_label);
                    if (cmdFont) {
                        if (!left_label.empty()) {
                            SDL_Surface* ls = TTF_RenderUTF8_Blended(cmdFont,
                                left_label.c_str(), textSDL);
                            if (ls) {
                                SDL_Rect dr = {4, barY + (cmdBarH - ls->h) / 2,
                                               ls->w, ls->h};
                                SDL_BlitSurface(ls, nullptr, scr, &dr);
                                SDL_FreeSurface(ls);
                            }
                        }
                        if (!right_label.empty()) {
                            SDL_Surface* rs = TTF_RenderUTF8_Blended(cmdFont,
                                right_label.c_str(), textSDL);
                            if (rs) {
                                SDL_Rect dr = {sw - rs->w - 4,
                                               barY + (cmdBarH - rs->h) / 2,
                                               rs->w, rs->h};
                                SDL_BlitSurface(rs, nullptr, scr, &dr);
                                SDL_FreeSurface(rs);
                            }
                        }
                        // Center: "i of N"
                        char counter[32];
                        snprintf(counter, sizeof(counter), "%d/%d",
                                 ld.selected + 1, total);
                        SDL_Surface* cs = TTF_RenderUTF8_Blended(cmdFont, counter, textSDL);
                        if (cs) {
                            SDL_Rect dr = {(sw - cs->w) / 2,
                                           barY + (cmdBarH - cs->h) / 2,
                                           cs->w, cs->h};
                            SDL_BlitSurface(cs, nullptr, scr, &dr);
                            SDL_FreeSurface(cs);
                        }
                    }

                    if (!d.flush()) throw QuitRequest{};

                    auto presses = d.take_key_presses();
                    d.take_key_releases();  // drain
                    // Phone profiles can deliver both the MIDP code AND the
                    // numeric-keypad alias for the same physical press
                    // (Sony-Ericsson sends -1 plus '2' for D-pad UP), so
                    // collapse into per-action booleans first and apply
                    // each action at most once per frame.
                    bool act_up = false, act_down = false,
                         act_fire = false, act_soft1 = false, act_soft2 = false;
                    for (int key : presses) {
                        if (key == -1 || key == '2') act_up    = true;
                        if (key == -2 || key == '8') act_down  = true;
                        if (key == -5 || key == '5') act_fire  = true;
                        if (key == -6)               act_soft1 = true;
                        if (key == -7)               act_soft2 = true;
                    }
                    if (act_up   && ld.selected > 0)         ld.selected--;
                    if (act_down && ld.selected < total - 1) ld.selected++;
                    if (act_fire || act_soft1) {
                        ObjRef cmd = act_soft1 ? left_cmd : right_cmd;
                        if (cmd == NULL_REF && !act_soft1)
                            cmd = ld.select_command;
                        if (cmd == NULL_REF && right_cmd != NULL_REF)
                            cmd = right_cmd;
                        if (cmd != NULL_REF) { fire_command(cmd); return; }
                    }
                    if (act_soft2) {
                        if (left_cmd != NULL_REF) {
                            fire_command(left_cmd);
                            return;
                        }
                        throw QuitRequest{};
                    }
                    SDL_Delay(30);
                }
                return;
            }

            // Alert (single-arg setCurrent): we don't render an Alert UI,
            // so following real J2ME's "after OK return to previous screen"
            // behaviour by leaving g_current_displayable untouched. Anno
            // 1503 sets a welcome Alert (this.cb) and then later runs game
            // logic that checks `Display.getCurrent() == this(canvas)` —
            // updating current to the Alert here makes that check fail
            // forever and freezes input handling. Print the alert text so
            // the user still sees the message in the log.
            auto ait = g_alerts.find(displayable);
            if (ait != g_alerts.end()) {
                std::fprintf(stderr, "[alert] %s%s%s\n",
                    ait->second.title.c_str(),
                    ait->second.title.empty() || ait->second.text.empty() ? "" : ": ",
                    ait->second.text.c_str());
                if (std::getenv("J2ME_TRACE_DISP"))
                    std::fprintf(stderr, "[disp] setCurrent(Alert %u) — keeping prior current\n",
                                 (unsigned)displayable);
                return;
            }

            // Not a List or Alert — remember as current canvas & call showNotify().
            extern ObjRef g_current_displayable;
            g_current_displayable = displayable;
            if (std::getenv("J2ME_TRACE_DISP")) {
                HeapObject* dobj = v.heap().deref(displayable);
                std::fprintf(stderr, "[disp] setCurrent -> %u (class=%s)\n",
                             (unsigned)displayable,
                             (dobj && dobj->klass) ? dobj->klass->name.c_str() : "?");
            }
            HeapObject* obj = v.heap().deref(displayable);
            if (!obj || !obj->klass) return;
            MethodDef* sn = obj->klass->resolve_virtual("showNotify", "()V");
            if (sn) {
                try {
                    v.invoke(sn, obj->klass, {Slot::from_ref(displayable)});
                } catch (const QuitRequest&) { throw; }
                catch (...) {}
            }
            // Real MIDP invokes paint() on the canvas immediately after
            // setCurrent so the user sees it without needing input. Older
            // titles (Puzzle Bobble 2003) do all their work in the MIDlet
            // constructor and leave startApp() empty — without this kick,
            // paint never fires, key delivery never starts, and the game
            // sits idle forever. Route through Canvas.repaint()V which our
            // natives resolve to do_repaint (lazy Display::open + paint +
            // flush).
            MethodDef* rp = obj->klass->resolve_virtual("repaint", "()V");
            if (rp) {
                try {
                    v.invoke(rp, obj->klass, {Slot::from_ref(displayable)});
                } catch (const QuitRequest&) { throw; }
                catch (...) {}
            }
        });

    // ── javax.microedition.lcdui.List ──────────────────────────────────────────

    vm.register_native("javax/microedition/lcdui/List",
        "<init>", "(Ljava/lang/String;I)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            ObjRef self = args[0].as_ref();
            ListData ld;
            ld.title = v.string_value(args[1].as_ref());
            ld.type = args[2].as_int();
            g_lists[self] = std::move(ld);
        });

    vm.register_native("javax/microedition/lcdui/List",
        "<init>", "(Ljava/lang/String;I[Ljava/lang/String;[Ljavax/microedition/lcdui/Image;)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            ObjRef self = args[0].as_ref();
            ListData ld;
            ld.title = v.string_value(args[1].as_ref());
            ld.type = args[2].as_int();
            ObjRef str_arr = args[3].as_ref();
            HeapObject* arr = v.heap().deref(str_arr);
            if (arr) {
                for (int32_t i = 0; i < arr->array_length(); i++) {
                    ObjRef sref = arr->array_slots()[i].as_ref();
                    ld.items.push_back({sref, v.string_value(sref)});
                }
            }
            g_lists[self] = std::move(ld);
        });

    vm.register_native("javax/microedition/lcdui/List",
        "append", "(Ljava/lang/String;Ljavax/microedition/lcdui/Image;)I",
        [](VM& v, Frame& f, std::span<Slot> args) {
            auto it = g_lists.find(args[0].as_ref());
            if (it != g_lists.end()) {
                ObjRef sref = args[1].as_ref();
                it->second.items.push_back({sref, v.string_value(sref)});
                f.push_int((int32_t)it->second.items.size() - 1);
            } else {
                f.push_int(0);
            }
        });

    vm.register_native("javax/microedition/lcdui/List",
        "getSelectedIndex", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_lists.find(args[0].as_ref());
            f.push_int(it != g_lists.end() ? it->second.selected : 0);
        });

    vm.register_native("javax/microedition/lcdui/List",
        "setSelectedIndex", "(IZ)V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto it = g_lists.find(args[0].as_ref());
            if (it != g_lists.end()) it->second.selected = args[1].as_int();
        });

    vm.register_native("javax/microedition/lcdui/List",
        "size", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_lists.find(args[0].as_ref());
            f.push_int(it != g_lists.end() ? (int32_t)it->second.items.size() : 0);
        });

    vm.register_native("javax/microedition/lcdui/List",
        "getString", "(I)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            auto it = g_lists.find(args[0].as_ref());
            int idx = args[1].as_int();
            if (it != g_lists.end() && idx >= 0
                && idx < (int)it->second.items.size()
                && it->second.items[idx].ref != NULL_REF)
                // Return the original ObjRef so == against the ref the
                // caller appended (e.g. a Command's getLabel() result)
                // succeeds — Anno 1503's commandAction matches by identity.
                f.push_ref(it->second.items[idx].ref);
            else
                f.push_ref(v.new_string(""));
        });

    vm.register_native("javax/microedition/lcdui/List",
        "delete", "(I)V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto it = g_lists.find(args[0].as_ref());
            int idx = args[1].as_int();
            if (it != g_lists.end() && idx >= 0 && idx < (int)it->second.items.size())
                it->second.items.erase(it->second.items.begin() + idx);
        });

    vm.register_native("javax/microedition/lcdui/List",
        "deleteAll", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto it = g_lists.find(args[0].as_ref());
            if (it != g_lists.end()) it->second.items.clear();
        });

    // List inherits setCommandListener and addCommand from Displayable
    // Store the command listener for List objects
    vm.register_native("javax/microedition/lcdui/List",
        "setCommandListener", "(Ljavax/microedition/lcdui/CommandListener;)V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto it = g_lists.find(args[0].as_ref());
            if (it != g_lists.end()) it->second.command_listener = args[1].as_ref();
        });

    vm.register_native("javax/microedition/lcdui/List",
        "addCommand", "(Ljavax/microedition/lcdui/Command;)V",
        [](VM&, Frame&, std::span<Slot> args) {
            ObjRef list = args[0].as_ref();
            ObjRef cmd  = args[1].as_ref();
            // First command added doubles as the implicit select target.
            auto it = g_lists.find(list);
            if (it != g_lists.end() && it->second.select_command == NULL_REF)
                it->second.select_command = cmd;
            // Mirror to the shared Displayable command vector so the List
            // renderer's softbar can pick BACK/EXIT vs OK/ITEM commands.
            auto& cmds = g_commands[list];
            if (std::find(cmds.begin(), cmds.end(), cmd) == cmds.end())
                cmds.push_back(cmd);
        });

    // List.SELECT_COMMAND — static field, used by IMPLICIT lists
    vm.register_native("javax/microedition/lcdui/List",
        "setSelectCommand", "(Ljavax/microedition/lcdui/Command;)V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto it = g_lists.find(args[0].as_ref());
            if (it != g_lists.end()) it->second.select_command = args[1].as_ref();
        });

    vm.register_native("javax/microedition/lcdui/Display",
        "callSerially", "(Ljava/lang/Runnable;)V",
        [](VM&, Frame&, std::span<Slot> args) {
            // MIDP semantics: queue the Runnable to run on the event thread
            // *after* the current repaint cycle. Bejeweled Twist drives its
            // entire frame loop through callSerially (Game.run() reschedules
            // itself), so spawning a new green thread per call (the previous
            // implementation) produced unbounded thread growth and the game
            // never visibly progressed past its loading screen. Drain the
            // queue from the bootstrap event-pump so each batch runs once
            // per pump tick.
            ObjRef r = args[1].as_ref();
            if (r != NULL_REF) g_callserially_queue.push_back(r);
        });

    // ── GameCanvas ────────────────────────────────────────────────────────────

    vm.register_noop("javax/microedition/lcdui/game/GameCanvas",
        "<init>", "(Z)V",
        "suppressKeyEvents arg ignored; we always deliver key events",
        [](VM&, Frame&, std::span<Slot>) {});

    // GameCanvas inherits Canvas.getGameAction; games call it via GameCanvas
    // class directly in ~230 cases — mirror.
    vm.register_native("javax/microedition/lcdui/game/GameCanvas",
        "getGameAction", "(I)I",
        [](VM&, Frame& f, std::span<Slot> args) {
            int32_t key = args[1].as_int();
            int32_t action = 0;
            switch (key) {
                case -1: case '2': action = 1; break;  // UP
                case -3: case '4': action = 2; break;  // LEFT
                case -4: case '6': action = 5; break;  // RIGHT
                case -2: case '8': action = 6; break;  // DOWN
                case -5: case '5': action = 8; break;  // FIRE
            }
            f.push_int(action);
        });

    // BIOS GameCanvas.<init>(boolean) calls this package-private static leaf.
    vm.register_noop("javax/microedition/lcdui/game/GameCanvas",
        "setSuppressKeyEvents",
        "(Ljavax/microedition/lcdui/Canvas;Z)V",
        "suppressKeyEvents not tracked; we always deliver key events",
        [](VM&, Frame&, std::span<Slot>) {});
    // GameCanvas.getKeyStates returns the OR of every direction/FIRE/GAME_*
    // bit currently held — keyboard *and* on-screen keypad. Display already
    // maintains this bitmask; the previous stub returned 0, which deadlocked
    // poll-driven menus (Final Fantasy's language picker, etc.) that wait
    // for any key bit to flip on.
    //
    // Many such games' main loops poll-and-spin without ever calling
    // Thread.yield / Canvas.repaint, so SDL events would otherwise never
    // get pumped and the bitmask would stay forever stale. Pump them here
    // before reading so each call sees an up-to-date snapshot.
    vm.register_native("javax/microedition/lcdui/game/GameCanvas",
        "getKeyStates", "()I",
        [](VM&, Frame& f, std::span<Slot>) {
            Display& d = Display::instance();
            if (d.is_open() && !d.flush()) throw QuitRequest{};
            f.push_int(d.key_states());
        });
    vm.register_noop("javax/microedition/lcdui/game/GameCanvas",
        "flushGraphics", "()V",
        "we draw direct to Display surface; no back-buffer to flip",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("javax/microedition/lcdui/game/GameCanvas",
        "getGraphics", "()Ljavax/microedition/lcdui/Graphics;",
        [](VM& v, Frame& f, std::span<Slot>) {
            f.push_ref(v.new_object(
                v.loader().find_or_stub("javax/microedition/lcdui/Graphics")));
        });

    // ── Canvas ────────────────────────────────────────────────────────────────

    vm.register_noop("javax/microedition/lcdui/Canvas",
        "setFullScreenMode", "(Z)V",
        "single window size; no chrome to hide",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("javax/microedition/lcdui/Canvas",
        "showNotify", "()V",
        "base-class hook; Java subclasses override",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("javax/microedition/lcdui/Canvas",
        "hideNotify", "()V",
        "base-class hook; Java subclasses override",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("javax/microedition/lcdui/Canvas",
        "sizeChanged", "(II)V",
        "base-class hook; Java subclasses override",
        [](VM&, Frame&, std::span<Slot>) {});

    // Input callbacks — Canvas defines these as protected hooks. Subclasses
    // override them; many games' overrides call super.keyPressed(k) which
    // resolves to this base-class no-op. Without it, super-call hits the
    // auto-stub fallback (still works but spams logs and bumps scan count).
    vm.register_noop("javax/microedition/lcdui/Canvas",
        "keyPressed", "(I)V",
        "base-class no-op; subclasses override",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("javax/microedition/lcdui/Canvas",
        "keyReleased", "(I)V",
        "base-class no-op; subclasses override",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("javax/microedition/lcdui/Canvas",
        "keyRepeated", "(I)V",
        "base-class no-op; subclasses override",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("javax/microedition/lcdui/Canvas",
        "pointerPressed", "(II)V",
        "base-class no-op; subclasses override",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("javax/microedition/lcdui/Canvas",
        "pointerReleased", "(II)V",
        "base-class no-op; subclasses override",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_noop("javax/microedition/lcdui/Canvas",
        "pointerDragged", "(II)V",
        "base-class no-op; subclasses override",
        [](VM&, Frame&, std::span<Slot>) {});

    // Canvas.getKeyCode(gameAction) — inverse of getGameAction.
    vm.register_native("javax/microedition/lcdui/Canvas",
        "getKeyCode", "(I)I",
        [](VM&, Frame& f, std::span<Slot> args) {
            int32_t a = args[1].as_int();
            int32_t k = 0;
            switch (a) {
                case 1:  k = -1; break;  // UP
                case 2:  k = -3; break;  // LEFT
                case 5:  k = -4; break;  // RIGHT
                case 6:  k = -2; break;  // DOWN
                case 8:  k = -5; break;  // FIRE
                case 9:  k = -10; break; // GAME_A
                case 10: k = -11; break; // GAME_B
                case 11: k = -12; break; // GAME_C
                case 12: k = -13; break; // GAME_D
            }
            f.push_int(k);
        });

    // Canvas.getKeyName: Same mapping as KeyConverter.getKeyName but called
    // directly off Canvas in many games.
    vm.register_native("javax/microedition/lcdui/Canvas",
        "getKeyName", "(I)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            int32_t k = args[1].as_int();
            const char* n = "";
            switch (k) {
                case -1: n = "Up"; break;
                case -2: n = "Down"; break;
                case -3: n = "Left"; break;
                case -4: n = "Right"; break;
                case -5: n = "Select"; break;
                case -6: n = "Soft1"; break;
                case -7: n = "Soft2"; break;
                default:
                    if (k >= '0' && k <= '9') {
                        char buf[2] = { (char)k, 0 };
                        f.push_ref(v.new_string(buf)); return;
                    }
                    if (k == '*') { f.push_ref(v.new_string("*")); return; }
                    if (k == '#') { f.push_ref(v.new_string("#")); return; }
                    break;
            }
            f.push_ref(v.new_string(n));
        });

    // RecordStoreException + sibling exception classes inherit Throwable's
    // printStackTrace, but the methodref is on the subclass so the scan (and
    // some early-bound bytecode) doesn't see Throwable's registration. Stub
    // explicitly on the common RMS exception types.
    for (const char* k : {
        "javax/microedition/rms/RecordStoreException",
        "javax/microedition/rms/RecordStoreNotOpenException",
        "javax/microedition/rms/RecordStoreFullException",
        "javax/microedition/rms/RecordStoreNotFoundException",
        "javax/microedition/rms/InvalidRecordIDException",
        "javax/microedition/io/ConnectionNotFoundException",
        "javax/microedition/media/MediaException",
        "javax/microedition/m3g/M3GException",
        "javax/wireless/messaging/MessageConnection",
        "javax/microedition/midlet/MIDletStateChangeException",
    }) {
        vm.register_noop(k, "printStackTrace", "()V",
            "exception subclass — inherits Throwable's silent printStackTrace",
            [](VM&, Frame&, std::span<Slot>) {});
        vm.register_noop(k, "<init>", "()V",
            "exception subclass — no message field",
            [](VM&, Frame&, std::span<Slot>) {});
        vm.register_noop(k, "<init>", "(Ljava/lang/String;)V",
            "exception subclass — message arg discarded",
            [](VM&, Frame&, std::span<Slot>) {});
    }

    // ── Alert ─────────────────────────────────────────────────────────────────
    // Per-instance title/string/timeout/type stored in file-scope g_alerts so
    // Display.setCurrent(Alert,…) above can read them too. We don't render a
    // modal dialog visually; instead the alert text is printed to stderr when
    // shown, and setCurrent forwards to `next` so the game keeps going.
    vm.register_native("javax/microedition/lcdui/Alert",
        "<init>", "(Ljava/lang/String;)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            AlertData a;
            a.title = args[1].as_ref() == NULL_REF ? std::string()
                    : v.string_value(args[1].as_ref());
            g_alerts[args[0].as_ref()] = std::move(a);
        });
    vm.register_native("javax/microedition/lcdui/Alert", "<init>",
        "(Ljava/lang/String;Ljava/lang/String;"
        "Ljavax/microedition/lcdui/Image;Ljavax/microedition/lcdui/AlertType;)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            AlertData a;
            if (args[1].as_ref() != NULL_REF) a.title = v.string_value(args[1].as_ref());
            if (args[2].as_ref() != NULL_REF) a.text  = v.string_value(args[2].as_ref());
            // args[3] = Image (icon, ignored)
            // args[4] = AlertType
            g_alerts[args[0].as_ref()] = std::move(a);
        });
    vm.register_native("javax/microedition/lcdui/Alert",
        "setType", "(Ljavax/microedition/lcdui/AlertType;)V",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("javax/microedition/lcdui/Alert",
        "setTimeout", "(I)V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto it = g_alerts.find(args[0].as_ref());
            if (it != g_alerts.end()) it->second.timeout = args[1].as_int();
        });
    vm.register_native("javax/microedition/lcdui/Alert",
        "setString", "(Ljava/lang/String;)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            auto it = g_alerts.find(args[0].as_ref());
            if (it == g_alerts.end()) return;
            it->second.text = args[1].as_ref() == NULL_REF
                ? std::string() : v.string_value(args[1].as_ref());
        });
    vm.register_native("javax/microedition/lcdui/Alert",
        "getString", "()Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            auto it = g_alerts.find(args[0].as_ref());
            f.push_ref(it != g_alerts.end()
                ? v.new_string(it->second.text.c_str()) : NULL_REF);
        });
    vm.register_native("javax/microedition/lcdui/Alert",
        "getTimeout", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_alerts.find(args[0].as_ref());
            f.push_int(it != g_alerts.end() ? it->second.timeout : 2000);
        });
    vm.register_native("javax/microedition/lcdui/Alert",
        "getDefaultTimeout", "()I",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(2000); });

    // AlertType.playSound — we don't have system notification tones.
    vm.register_native("javax/microedition/lcdui/AlertType",
        "playSound", "(Ljavax/microedition/lcdui/Display;)Z",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(0); });

    // ToneControl.setSequence — we don't have a tone synthesizer; swallow.
    vm.register_stub("javax/microedition/media/control/ToneControl",
        "setSequence", "([B)V",
        "no tone synthesizer; sequence discarded",
        [](VM&, Frame&, std::span<Slot>) {});

    // List.setFont(int elementNum, Font) — no font routing per element.
    vm.register_stub("javax/microedition/lcdui/List",
        "setFont", "(ILjavax/microedition/lcdui/Font;)V",
        "List per-element fonts not tracked; no visual difference",
        [](VM&, Frame&, std::span<Slot>) {});

    // Displayable.setTitle/getTitle on the base class — ~146 JARs bind here.
    // Form overrides in lcdui_natives; this catches all other subclasses.
    vm.register_native("javax/microedition/lcdui/Displayable",
        "setTitle", "(Ljava/lang/String;)V",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("javax/microedition/lcdui/Displayable",
        "getTitle", "()Ljava/lang/String;",
        [](VM&, Frame& f, std::span<Slot>) { f.push_ref(NULL_REF); });

    // GameCanvas.getKeyCode/getKeyName — these are actually on Canvas but the
    // methodref is pinned to GameCanvas in ~300 JARs. Re-register for GameCanvas.
    vm.register_native("javax/microedition/lcdui/game/GameCanvas",
        "getKeyCode", "(I)I",
        [](VM&, Frame& f, std::span<Slot> args) {
            int32_t a = args[1].as_int();
            int32_t k = 0;
            switch (a) {
                case 1:  k = -1; break; case 2:  k = -3; break;
                case 5:  k = -4; break; case 6:  k = -2; break;
                case 8:  k = -5; break; case 9:  k = -10; break;
                case 10: k = -11; break; case 11: k = -12; break;
                case 12: k = -13; break;
            }
            f.push_int(k);
        });
    vm.register_native("javax/microedition/lcdui/game/GameCanvas",
        "getKeyName", "(I)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            int32_t k = args[1].as_int();
            const char* n = "";
            switch (k) {
                case -1: n = "Up"; break;
                case -2: n = "Down"; break;
                case -3: n = "Left"; break;
                case -4: n = "Right"; break;
                case -5: n = "Select"; break;
                case -6: n = "Soft1"; break;
                case -7: n = "Soft2"; break;
                default:
                    if (k >= '0' && k <= '9') {
                        char buf[2] = { (char)k, 0 };
                        f.push_ref(v.new_string(buf)); return;
                    }
                    if (k == '*') { f.push_ref(v.new_string("*")); return; }
                    if (k == '#') { f.push_ref(v.new_string("#")); return; }
                    break;
            }
            f.push_ref(v.new_string(n));
        });
    // Canvas.getWidth/getHeight are registered in graphics_natives.cpp
    // (they need Display::instance() which lives there).

    // getGameAction maps key codes to MIDP game actions.
    // MIDP game action constants: UP=1, LEFT=2, RIGHT=5, DOWN=6, FIRE=8, A=9, B=10, C=11, D=12
    // Key codes: UP=-1, DOWN=-2, LEFT=-3, RIGHT=-4, FIRE=-5; also numpad: 2/8/4/6/5
    vm.register_native("javax/microedition/lcdui/Canvas",
        "getGameAction", "(I)I",
        [](VM&, Frame& f, std::span<Slot> args) {
            int32_t key = args[1].as_int();
            int32_t action = 0;
            switch (key) {
                case -1: case '2': action = 1; break;  // UP
                case -3: case '4': action = 2; break;  // LEFT
                case -4: case '6': action = 5; break;  // RIGHT
                case -2: case '8': action = 6; break;  // DOWN
                case -5: case '5': action = 8; break;  // FIRE
            }
            f.push_int(action);
        });

    // BIOS's Canvas.getKeyCode/getGameAction call into a static helper class
    // KeyConverter for platform-specific mappings. Mirror our Canvas logic.
    vm.register_native("javax/microedition/lcdui/KeyConverter",
        "getKeyCode", "(I)I",
        [](VM&, Frame& f, std::span<Slot> args) {
            // Game action → key code (inverse of Canvas.getGameAction).
            // Cover all MIDP game actions so BIOS's Canvas.getKeyCode never
            // sees a 0 return (which it treats as an invalid action).
            int32_t action = args[0].as_int();
            int32_t key = 0;
            switch (action) {
                case 1:  key = -1;  break;  // UP
                case 2:  key = -3;  break;  // LEFT
                case 5:  key = -4;  break;  // RIGHT
                case 6:  key = -2;  break;  // DOWN
                case 8:  key = -5;  break;  // FIRE
                case 9:  key = -10; break;  // GAME_A
                case 10: key = -11; break;  // GAME_B
                case 11: key = -12; break;  // GAME_C
                case 12: key = -13; break;  // GAME_D
            }
            f.push_int(key);
        });
    vm.register_native("javax/microedition/lcdui/KeyConverter",
        "getGameAction", "(I)I",
        [](VM&, Frame& f, std::span<Slot> args) {
            int32_t key = args[0].as_int();
            int32_t action = 0;
            switch (key) {
                case -1: case '2': action = 1; break;
                case -3: case '4': action = 2; break;
                case -4: case '6': action = 5; break;
                case -2: case '8': action = 6; break;
                case -5: case '5': action = 8; break;
            }
            f.push_int(action);
        });
    vm.register_native("javax/microedition/lcdui/KeyConverter",
        "getSystemKey", "(I)I",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(0); });
    vm.register_native("javax/microedition/lcdui/KeyConverter",
        "getKeyName", "(I)Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            int32_t k = args[0].as_int();
            const char* n = "";
            switch (k) {
                case -1: n = "Up"; break;
                case -2: n = "Down"; break;
                case -3: n = "Left"; break;
                case -4: n = "Right"; break;
                case -5: n = "Select"; break;
                case -6: n = "Soft1"; break;
                case -7: n = "Soft2"; break;
                default:
                    if (k >= '0' && k <= '9') {
                        char buf[2] = { (char)k, 0 };
                        f.push_ref(v.new_string(buf)); return;
                    }
                    if (k == '*') { f.push_ref(v.new_string("*")); return; }
                    if (k == '#') { f.push_ref(v.new_string("#")); return; }
                    break;
            }
            f.push_ref(v.new_string(n));
        });


    // ── javax.microedition.rms.RecordStore ───────────────────────────────────
    // Simple in-memory record store: g_record_stores[name] = list of byte arrays.
    // Records are 1-based: id 1 = index 0.
    // g_recordstore_names maps ObjRef -> store name.

    // Helper to look up store name from a RecordStore ObjRef
    auto rs_name = [](ObjRef ref) -> const std::string& {
        static std::string empty;
        auto it = g_recordstore_names.find(ref);
        return it != g_recordstore_names.end() ? it->second : empty;
    };

    vm.register_native("javax/microedition/rms/RecordStore",
        "openRecordStore",
        "(Ljava/lang/String;Z)Ljavax/microedition/rms/RecordStore;",
        [rs_name](VM& v, Frame& f, std::span<Slot> args) {
            std::string name = v.string_value(args[0].as_ref());
            bool createIfNeeded = args[1].as_int() != 0;
            if (g_record_stores.find(name) == g_record_stores.end()) {
                // Try loading from disk; if nothing was loaded and
                // createIfNeeded is false, throw RecordStoreNotFoundException
                // so games can detect "no save yet" correctly. Wolfenstein RPG
                // opens SDFWORLD with createIfNeeded=false on startup to
                // check for an existing save; without this the dummy empty
                // store is returned and the first readInt() throws
                // EOFException → error screen.
                rms_load(name);
                if (g_record_stores.find(name) == g_record_stores.end()) {
                    if (!createIfNeeded) {
                        throw JvmException{NULL_REF,
                            "RecordStoreNotFoundException", ""};
                    }
                    g_record_stores[name]; // create empty entry
                }
            }
            ObjRef rs = v.heap().alloc_object(
                v.loader().find_or_stub("javax/microedition/rms/RecordStore"), 0);
            g_recordstore_names[rs] = name;
            f.push_ref(rs);
        });

    vm.register_native("javax/microedition/rms/RecordStore",
        "getNumRecords", "()I",
        [rs_name](VM&, Frame& f, std::span<Slot> args) {
            const std::string& name = rs_name(args[0].as_ref());
            auto it = g_record_stores.find(name);
            f.push_int(it != g_record_stores.end() ? (int32_t)it->second.size() : 0);
        });

    vm.register_native("javax/microedition/rms/RecordStore",
        "getSizeAvailable", "()I",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(8 * 1024 * 1024); });

    // 4-arg openRecordStore(name, create, authmode, writable) — delegate to
    // 2-arg impl, ignoring authmode/writable which we don't enforce.
    vm.register_native("javax/microedition/rms/RecordStore",
        "openRecordStore",
        "(Ljava/lang/String;ZIZ)Ljavax/microedition/rms/RecordStore;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            ClassDef* k = v.loader().find_or_stub("javax/microedition/rms/RecordStore");
            MethodDef* m = k->find_method("openRecordStore",
                "(Ljava/lang/String;Z)Ljavax/microedition/rms/RecordStore;");
            if (!m) { f.push_ref(NULL_REF); return; }
            auto r = v.invoke(m, k, std::vector<Slot>{args[0], args[1]});
            f.push_ref(r.empty() ? NULL_REF : r[0].as_ref());
        });

    vm.register_native("javax/microedition/rms/RecordStore",
        "getLastModified", "()J",
        [](VM&, Frame& f, std::span<Slot>) { f.push_long(0); });
    vm.register_native("javax/microedition/rms/RecordStore",
        "getVersion", "()I",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(1); });

    vm.register_native("javax/microedition/rms/RecordStore",
        "getSize", "()I",
        [rs_name](VM&, Frame& f, std::span<Slot> args) {
            const std::string& name = rs_name(args[0].as_ref());
            auto it = g_record_stores.find(name);
            int32_t total = 0;
            if (it != g_record_stores.end())
                for (auto& r : it->second) total += (int32_t)r.size();
            f.push_int(total);
        });

    vm.register_native("javax/microedition/rms/RecordStore",
        "addRecord", "([BII)I",
        [rs_name](VM& v, Frame& f, std::span<Slot> args) {
            const std::string& name = rs_name(args[0].as_ref());
            ObjRef arr = args[1].as_ref();
            int32_t offset = args[2].as_int();
            int32_t length = args[3].as_int();
            auto& recs = g_record_stores[name];
            HeapObject* arrObj = v.heap().deref(arr);
            std::vector<uint8_t> bytes;
            if (arrObj && length > 0) {
                uint8_t* data = arrObj->array_bytes();
                bytes.assign(data + offset, data + offset + length);
            }
            recs.push_back(std::move(bytes));
            f.push_int((int32_t)recs.size());
            rms_save(name);
        });

    vm.register_native("javax/microedition/rms/RecordStore",
        "getRecord", "(I)[B",
        [rs_name](VM& v, Frame& f, std::span<Slot> args) {
            const std::string& name = rs_name(args[0].as_ref());
            int32_t id = args[1].as_int();
            auto it = g_record_stores.find(name);
            if (it == g_record_stores.end() || id < 1 || id > (int32_t)it->second.size()) {
                // Spec: throw InvalidRecordIDException when no record matches.
                // Returning null trips MIDP code that legitimately catches this
                // exception to fall back to defaults (e.g. Asphalt 3D's settings
                // load NPE'd at g.c@734 trying to baload a null result).
                ClassDef* exk = v.loader().find_or_stub(
                    "javax/microedition/rms/InvalidRecordIDException");
                ObjRef ex = v.heap().alloc_object(exk, 0);
                throw JvmException{ex, "InvalidRecordIDException", {}};
            }
            const auto& bytes = it->second[id - 1];
            ObjRef arr = v.heap().alloc_prim_array(ArrayType::Byte,
                (int32_t)bytes.size(), v.loader().find_or_stub("[B"));
            HeapObject* arrObj = v.heap().deref(arr);
            if (arrObj && !bytes.empty())
                std::memcpy(arrObj->array_bytes(), bytes.data(), bytes.size());
            f.push_ref(arr);
        });

    // Buffer-copy variant: read record `id` into buffer[offset..]. Returns
    // the number of bytes copied (spec). Many games prefer this to avoid
    // allocating a fresh byte[] per read.
    vm.register_native("javax/microedition/rms/RecordStore",
        "getRecord", "(I[BI)I",
        [rs_name](VM& v, Frame& f, std::span<Slot> args) {
            const std::string& name = rs_name(args[0].as_ref());
            int32_t id     = args[1].as_int();
            ObjRef buf_ref = args[2].as_ref();
            int32_t offset = args[3].as_int();
            auto it = g_record_stores.find(name);
            if (it == g_record_stores.end() ||
                id < 1 || id > (int32_t)it->second.size()) {
                ClassDef* exk = v.loader().find_or_stub(
                    "javax/microedition/rms/InvalidRecordIDException");
                ObjRef ex = v.heap().alloc_object(exk, 0);
                throw JvmException{ex, "InvalidRecordIDException", {}};
            }
            if (buf_ref == NULL_REF) { f.push_int(0); return; }
            const auto& bytes = it->second[id - 1];
            HeapObject* buf = v.heap().deref(buf_ref);
            if (!buf || offset < 0) { f.push_int(0); return; }
            int32_t cap = buf->array_length() - offset;
            int32_t n   = (int32_t)bytes.size();
            if (n > cap) n = cap < 0 ? 0 : cap;
            if (n > 0)
                std::memcpy(buf->array_bytes() + offset, bytes.data(), n);
            f.push_int(n);
        });

    vm.register_native("javax/microedition/rms/RecordStore",
        "setRecord", "(I[BII)V",
        [rs_name](VM& v, Frame&, std::span<Slot> args) {
            const std::string& name = rs_name(args[0].as_ref());
            int32_t id = args[1].as_int();
            ObjRef arr = args[2].as_ref();
            int32_t offset = args[3].as_int();
            int32_t length = args[4].as_int();
            auto& recs = g_record_stores[name];
            if (id >= 1 && id <= (int32_t)recs.size()) {
                HeapObject* arrObj = v.heap().deref(arr);
                if (arrObj && length > 0) {
                    uint8_t* data = arrObj->array_bytes();
                    recs[id - 1].assign(data + offset, data + offset + length);
                }
            }
            rms_save(name);
        });

    vm.register_native("javax/microedition/rms/RecordStore",
        "deleteRecord", "(I)V",
        [rs_name](VM&, Frame&, std::span<Slot> args) {
            const std::string& name = rs_name(args[0].as_ref());
            int32_t id = args[1].as_int();
            auto& recs = g_record_stores[name];
            if (id >= 1 && id <= (int32_t)recs.size())
                recs[id - 1].clear();
            rms_save(name);
        });

    vm.register_noop("javax/microedition/rms/RecordStore",
        "closeRecordStore", "()V",
        "records persisted on every write; nothing to close",
        [](VM&, Frame&, std::span<Slot>) {});

    vm.register_native("javax/microedition/rms/RecordStore",
        "deleteRecordStore", "(Ljava/lang/String;)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            std::string name = v.string_value(args[0].as_ref());
            g_record_stores.erase(name);
            auto path = rms_path(name);
            if (fs::exists(path)) fs::remove(path);
        });

    vm.register_native("javax/microedition/rms/RecordStore",
        "getNextRecordID", "()I",
        [rs_name](VM&, Frame& f, std::span<Slot> args) {
            const std::string& name = rs_name(args[0].as_ref());
            auto it = g_record_stores.find(name);
            f.push_int(it != g_record_stores.end() ? (int32_t)it->second.size() + 1 : 1);
        });

    vm.register_native("javax/microedition/rms/RecordStore",
        "listRecordStores", "()[Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot>) {
            // List all record stores on disk + in memory
            std::vector<std::string> names;
            for (auto& [name, _] : g_record_stores)
                names.push_back(name);
            // Also scan the RMS directory for persisted stores
            if (!g_rms_dir.empty() && fs::exists(g_rms_dir)) {
                for (auto& entry : fs::directory_iterator(g_rms_dir)) {
                    if (entry.path().extension() == ".rms") {
                        std::string name = entry.path().stem().string();
                        if (g_record_stores.find(name) == g_record_stores.end())
                            names.push_back(name);
                    }
                }
            }
            if (names.empty()) { f.push_ref(NULL_REF); return; }
            // alloc_ref_array, not alloc_prim_array: the slots below hold
            // real handles, and the collector skips the payload of anything
            // allocated through the primitive path.
            ObjRef arr = v.heap().alloc_ref_array(
                (int32_t)names.size(),
                v.loader().find_or_stub("[Ljava/lang/String;"));
            HeapObject* arrObj = v.heap().deref(arr);
            for (int32_t i = 0; i < (int32_t)names.size(); i++)
                arrObj->array_slots()[i] = Slot::from_ref(v.new_string(names[i]));
            f.push_ref(arr);
        });

    vm.register_native("javax/microedition/rms/RecordStore",
        "getRecordSize", "(I)I",
        [rs_name](VM&, Frame& f, std::span<Slot> args) {
            const std::string& name = rs_name(args[0].as_ref());
            int32_t id = args[1].as_int();
            auto it = g_record_stores.find(name);
            if (it == g_record_stores.end() || id < 1 || id > (int32_t)it->second.size()) {
                f.push_int(0); return;
            }
            f.push_int((int32_t)it->second[id - 1].size());
        });

    // ── RecordEnumeration ──────────────────────────────────────────────────────
    // Simple iterator: tracks store name + current position.
    struct RecordEnum { std::string store; int32_t pos; };
    static std::unordered_map<ObjRef, RecordEnum> g_record_enums;

    vm.register_native("javax/microedition/rms/RecordStore",
        "enumerateRecords",
        "(Ljavax/microedition/rms/RecordFilter;Ljavax/microedition/rms/RecordComparator;Z)Ljavax/microedition/rms/RecordEnumeration;",
        [rs_name](VM& v, Frame& f, std::span<Slot> args) {
            const std::string& name = rs_name(args[0].as_ref());
            // args[1]=filter, args[2]=comparator, args[3]=keepUpdated — all ignored
            ObjRef enumRef = v.new_object(
                v.loader().find_or_stub("javax/microedition/rms/RecordEnumeration"));
            g_record_enums[enumRef] = {name, 0};
            f.push_ref(enumRef);
        });

    vm.register_native("javax/microedition/rms/RecordEnumeration",
        "hasNextElement", "()Z",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_record_enums.find(args[0].as_ref());
            if (it == g_record_enums.end()) { f.push_int(0); return; }
            auto& re = it->second;
            auto sit = g_record_stores.find(re.store);
            // Skip deleted (empty) records
            if (sit != g_record_stores.end()) {
                while (re.pos < (int32_t)sit->second.size() && sit->second[re.pos].empty())
                    re.pos++;
                f.push_int(re.pos < (int32_t)sit->second.size() ? 1 : 0);
            } else {
                f.push_int(0);
            }
        });

    vm.register_native("javax/microedition/rms/RecordEnumeration",
        "nextRecordId", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_record_enums.find(args[0].as_ref());
            if (it == g_record_enums.end()) { f.push_int(-1); return; }
            auto& re = it->second;
            auto sit = g_record_stores.find(re.store);
            if (sit != g_record_stores.end()) {
                while (re.pos < (int32_t)sit->second.size() && sit->second[re.pos].empty())
                    re.pos++;
                if (re.pos < (int32_t)sit->second.size()) {
                    f.push_int(re.pos + 1);  // 1-based ID
                    re.pos++;
                    return;
                }
            }
            f.push_int(-1);
        });

    vm.register_native("javax/microedition/rms/RecordEnumeration",
        "nextRecord", "()[B",
        [](VM& v, Frame& f, std::span<Slot> args) {
            auto it = g_record_enums.find(args[0].as_ref());
            if (it == g_record_enums.end()) { f.push_ref(NULL_REF); return; }
            auto& re = it->second;
            auto sit = g_record_stores.find(re.store);
            if (sit == g_record_stores.end()) { f.push_ref(NULL_REF); return; }
            while (re.pos < (int32_t)sit->second.size() && sit->second[re.pos].empty())
                re.pos++;
            if (re.pos >= (int32_t)sit->second.size()) { f.push_ref(NULL_REF); return; }
            const auto& bytes = sit->second[re.pos++];
            ObjRef arr = v.heap().alloc_prim_array(ArrayType::Byte,
                (int32_t)bytes.size(), v.loader().find_or_stub("[B"));
            HeapObject* arrObj = v.heap().deref(arr);
            if (arrObj && !bytes.empty())
                std::memcpy(arrObj->array_bytes(), bytes.data(), bytes.size());
            f.push_ref(arr);
        });

    vm.register_native("javax/microedition/rms/RecordEnumeration",
        "numRecords", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_record_enums.find(args[0].as_ref());
            if (it == g_record_enums.end()) { f.push_int(0); return; }
            auto sit = g_record_stores.find(it->second.store);
            if (sit == g_record_stores.end()) { f.push_int(0); return; }
            int32_t count = 0;
            for (auto& r : sit->second) if (!r.empty()) count++;
            f.push_int(count);
        });

    vm.register_native("javax/microedition/rms/RecordEnumeration",
        "destroy", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_record_enums.erase(args[0].as_ref());
        });

    vm.register_native("javax/microedition/rms/RecordEnumeration",
        "reset", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto it = g_record_enums.find(args[0].as_ref());
            if (it != g_record_enums.end()) it->second.pos = 0;
        });

    // ── PrintStream ───────────────────────────────────────────────────────────

    vm.register_native("java/io/PrintStream", "println",
        "(Ljava/lang/String;)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            printf("[j2me] %s\n", v.string_value(args[1].as_ref()).c_str());
        });
    vm.register_native("java/io/PrintStream", "println", "(I)V",
        [](VM&, Frame&, std::span<Slot> args) {
            printf("[j2me] %d\n", args[1].as_int()); });
    vm.register_native("java/io/PrintStream", "println", "()V",
        [](VM&, Frame&, std::span<Slot>) { printf("[j2me]\n"); });
    vm.register_native("java/io/PrintStream", "print",
        "(Ljava/lang/String;)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            printf("[j2me] %s", v.string_value(args[1].as_ref()).c_str());
        });

    // ── javax.microedition.media (MMAPI) ─────────────────────────────────────
    // Each Player is backed by either a Mix_Music* (MIDI) or Mix_Chunk* (WAV).

    struct PlayerData {
        Mix_Music* music = nullptr;   // for non-MIDI streamed formats (MP3/OGG/...)
        Mix_Chunk* chunk = nullptr;   // for WAV/PCM
        bool is_midi = false;         // true → playback uses Sonivox EAS via the
                                      //         music hook below, not music/chunk
        int loop_count = 1;           // -1 = indefinite
        int channel = -1;             // assigned mixer channel for chunks
        SDL_RWops* rw = nullptr;      // keep alive for SDL_mixer
        std::vector<uint8_t> buf;     // owns the byte data
        uint64_t start_us = 0;        // wall clock at last play
        int64_t  duration_us = -1;    // best-effort duration (-1 = unknown)
    };
    static std::unordered_map<ObjRef, PlayerData> g_players;
    static bool g_mixer_inited = false;

    auto ensure_mixer = []() {
        if (g_mixer_inited) return;
        // Request every codec we know how to feed. Mix_Init returns the
        // subset that actually loaded; MIDI is always built in, MP3/OGG/etc.
        // need their respective dynamic libraries (libmpg123, libvorbis).
        // Late-MIDP games ship MP3 background music; covering that codec
        // unblocks audio in many Connect2Media / EA / JAMDAT titles.
        int requested = MIX_INIT_MID | MIX_INIT_MP3 | MIX_INIT_OGG
                      | MIX_INIT_FLAC | MIX_INIT_MOD;
        int init_flags = Mix_Init(requested);
        // 48 kHz matches Android's native rate on Pixel 7; buffer bumped to
        // 4096 to exceed AAudio's 1772-frame burst window. Too small and the
        // stream auto-pauses between callbacks before samples are ready.
        if (Mix_OpenAudio(48000, MIX_DEFAULT_FORMAT, 2, 4096) < 0)
            fprintf(stderr, "[audio] Mix_OpenAudio failed: %s\n", Mix_GetError());
        else {
            int freq = 0, chans = 0; Uint16 fmt = 0;
            Mix_QuerySpec(&freq, &fmt, &chans);
            g_eas_mixer_rate = freq > 0 ? freq : 48000;
            g_eas_mixer_channels = chans > 0 ? chans : 2;
            fprintf(stderr, "[audio] device open: %dHz fmt=0x%x ch=%d "
                    "init=0x%x (requested=0x%x)\n",
                    freq, fmt, chans, init_flags, requested);
            int n = Mix_GetNumMusicDecoders();
            fprintf(stderr, "[audio] music decoders (%d):", n);
            for (int i = 0; i < n; ++i) fprintf(stderr, " %s", Mix_GetMusicDecoder(i));
            fprintf(stderr, "\n");
            if (eas::init()) {
                fprintf(stderr, "[audio] EAS ready: %dHz ch=%d\n",
                        eas::sample_rate(), eas::channels());
            } else {
                fprintf(stderr, "[audio] EAS init failed; MIDI will be silent\n");
            }
        }
        Mix_AllocateChannels(16);
        g_mixer_inited = true;
    };

    // Manager.createPlayer(InputStream, String contentType) → Player
    vm.register_native("javax/microedition/media/Manager",
        "createPlayer",
        "(Ljava/io/InputStream;Ljava/lang/String;)Ljavax/microedition/media/Player;",
        [ensure_mixer](VM& v, Frame& f, std::span<Slot> args) {
            ObjRef stream_ref = args[0].as_ref();
            std::string content_type = v.string_value(args[1].as_ref());
            // Read all bytes from the stream
            auto it = g_streams.find(stream_ref);
            if (it == g_streams.end()) {
                fprintf(stderr, "[audio] createPlayer(stream,'%s') -> empty (stream not found)\n",
                        content_type.c_str());
                // Return a valid but empty player so the game doesn't think sound init failed
                ObjRef dummy = v.new_object(
                    v.loader().find_or_stub("javax/microedition/media/Player"));
                g_players[dummy] = PlayerData{};
                f.push_ref(dummy);
                return;
            }
            StreamEntry& se = it->second;
            std::vector<uint8_t> data(se.data.begin() + se.pos, se.data.end());
            se.pos = (int32_t)se.data.size();
            fprintf(stderr, "[audio] createPlayer(stream,'%s') size=%zu hdr=%02x%02x%02x%02x\n",
                    content_type.c_str(), data.size(),
                    data.size() > 0 ? data[0] : 0,
                    data.size() > 1 ? data[1] : 0,
                    data.size() > 2 ? data[2] : 0,
                    data.size() > 3 ? data[3] : 0);

            ensure_mixer();

            ObjRef player_ref = v.new_object(
                v.loader().find_or_stub("javax/microedition/media/Player"));
            PlayerData pd;
            pd.buf = std::move(data);
            pd.rw = SDL_RWFromConstMem(pd.buf.data(), (int)pd.buf.size());

            // Classify into a "music" format (streamed: MIDI, MP3, OGG,
            // FLAC, MOD) or a "chunk" format (PCM WAV, raw). Music goes
            // through Mix_LoadMUS_RW which handles all the streaming
            // codecs uniformly; chunks go through Mix_LoadWAV_RW.
            //
            // Detection: content-type hints first, then magic-byte sniff.
            // The byte sniff is the more reliable signal — MIDP content
            // types are inconsistent across phones and games often pass
            // generic "audio/x-mp3" or "audio/mpeg" (or nothing useful).
            auto contains_ic = [&](const char* needle) {
                std::string ct = content_type;
                std::string nd = needle;
                for (auto& c : ct) c = (char)std::tolower((unsigned char)c);
                for (auto& c : nd) c = (char)std::tolower((unsigned char)c);
                return ct.find(nd) != std::string::npos;
            };
            const uint8_t* h = pd.buf.data();
            size_t hn = pd.buf.size();
            // Detect MIDI first — we don't trust Mix_LoadMUS_RW with it; route
            // through EAS instead at start() time.
            bool ct_says_midi = contains_ic("midi") || contains_ic("mid");
            bool magic_says_midi = hn >= 4 && h[0]=='M' && h[1]=='T'
                                          && h[2]=='h' && h[3]=='d';
            pd.is_midi = ct_says_midi || magic_says_midi;

            bool is_music = pd.is_midi
                         || contains_ic("mpeg") || contains_ic("mp3")
                         || contains_ic("ogg")  || contains_ic("vorbis")
                         || contains_ic("flac") || contains_ic("xm")
                         || contains_ic("mod");
            if (!is_music && hn >= 4) {
                // MP3: ID3v2 tag, or MPEG frame sync (0xFFE0 mask)
                if (h[0]=='I' && h[1]=='D' && h[2]=='3') is_music = true;
                else if (h[0]==0xFF && (h[1] & 0xE0) == 0xE0) is_music = true;
                // OGG: 'OggS'
                else if (h[0]=='O' && h[1]=='g' && h[2]=='g' && h[3]=='S') is_music = true;
                // FLAC: 'fLaC'
                else if (h[0]=='f' && h[1]=='L' && h[2]=='a' && h[3]=='C') is_music = true;
                // MOD: 4-letter signature at offset 1080 ("M.K.", "FLT4", etc.).
                // Don't bother sniffing — content-type catches most cases.
            }

            if (pd.is_midi) {
                // No Mix_Music* — Player.start() will hand pd.buf to EAS.
            } else if (is_music) {
                pd.music = Mix_LoadMUS_RW(pd.rw, 0);
                if (!pd.music) {
                    fprintf(stderr, "[audio] Mix_LoadMUS_RW failed: %s (size=%zu, head=",
                            Mix_GetError(), pd.buf.size());
                    size_t n = std::min<size_t>(16, pd.buf.size());
                    for (size_t i = 0; i < n; ++i) fprintf(stderr, "%02X ", pd.buf[i]);
                    fprintf(stderr, ")\n");
                }
            } else {
                pd.chunk = Mix_LoadWAV_RW(pd.rw, 0);
                if (!pd.chunk)
                    fprintf(stderr, "[audio] Mix_LoadWAV_RW failed: %s\n", Mix_GetError());
            }

            g_players[player_ref] = std::move(pd);
            f.push_ref(player_ref);
        });

    // Manager.createPlayer(String locator) → Player
    vm.register_native("javax/microedition/media/Manager",
        "createPlayer",
        "(Ljava/lang/String;)Ljavax/microedition/media/Player;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            std::string locator = args[0].as_ref() == NULL_REF
                ? std::string("(null)")
                : v.string_value(args[0].as_ref());
            fprintf(stderr, "[audio] createPlayer(locator='%s') -> empty stub\n",
                    locator.c_str());
            f.push_ref(v.new_object(
                v.loader().find_or_stub("javax/microedition/media/Player")));
        });

    vm.register_native("javax/microedition/media/Manager",
        "playTone", "(III)V",
        [](VM&, Frame&, std::span<Slot> args) {
            int note = args[0].as_int();
            int dur  = args[1].as_int();
            int vol  = args[2].as_int();
            fprintf(stderr, "[audio] playTone note=%d dur=%dms vol=%d\n",
                    note, dur, vol);
            if (dur <= 0 || vol <= 0) return;
            if (note < 0) note = 0; if (note > 127) note = 127;
            double freq = 440.0 * std::pow(2.0, (note - 69) / 12.0);
            int rate = 22050;
            int samples = (rate * dur) / 1000;
            if (samples <= 0) return;
            std::vector<int16_t> pcm(samples * 2);
            int16_t amp = (int16_t)(28000 * vol / 100);
            double phase = 0, step = 2.0 * M_PI * freq / rate;
            for (int i = 0; i < samples; ++i) {
                int16_t s = (int16_t)(amp * std::sin(phase));
                pcm[i*2] = pcm[i*2+1] = s;
                phase += step; if (phase > 2*M_PI) phase -= 2*M_PI;
            }
            Mix_Chunk* chunk = Mix_QuickLoad_RAW(
                (Uint8*)pcm.data(), (Uint32)(pcm.size() * sizeof(int16_t)));
            if (!chunk) return;
            int ch = Mix_PlayChannel(-1, chunk, 0);
            if (ch < 0) Mix_FreeChunk(chunk);
        });

    vm.register_native("javax/microedition/media/Manager",
        "getSupportedContentTypes",
        "(Ljava/lang/String;)[Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot>) {
            // Mirror the actual SDL2_mixer codec set we initialise. Games
            // sometimes branch on this list to pick which assets to load
            // (e.g. preferring MP3 over OGG when both are bundled), so it
            // pays to be honest rather than over-claim.
            const char* types[] = {
                "audio/midi", "audio/mid", "audio/x-mid",
                "audio/mpeg", "audio/mp3", "audio/x-mp3",
                "audio/ogg",  "audio/x-ogg", "application/ogg",
                "audio/x-wav", "audio/wav",
                "audio/x-tone-seq",
            };
            int n = (int)(sizeof(types)/sizeof(types[0]));
            ObjRef arr = v.heap().alloc_ref_array(n,
                v.loader().find_or_stub("[Ljava/lang/String;"));
            HeapObject* arrObj = v.heap().deref(arr);
            if (arrObj) {
                Slot* slots = arrObj->array_slots();
                for (int i = 0; i < n; ++i) slots[i] = Slot::from_ref(v.new_string(types[i]));
            }
            f.push_ref(arr);
        });

    vm.register_native("javax/microedition/media/Manager",
        "getSupportedProtocols",
        "(Ljava/lang/String;)[Ljava/lang/String;",
        [](VM& v, Frame& f, std::span<Slot>) {
            ObjRef arr = v.heap().alloc_ref_array(1,
                v.loader().find_or_stub("[Ljava/lang/String;"));
            HeapObject* arrObj = v.heap().deref(arr);
            if (arrObj) arrObj->array_slots()[0] = Slot::from_ref(v.new_string("device"));
            f.push_ref(arr);
        });

    vm.register_native("javax/microedition/media/Player",
        "addPlayerListener",
        "(Ljavax/microedition/media/PlayerListener;)V",
        [](VM& v, Frame&, std::span<Slot> args) {
            ObjRef player_ref = args[0].as_ref();
            ObjRef listener_ref = args[1].as_ref();
            g_player_listeners[player_ref] = listener_ref;
            // Do NOT fire "deviceAvailable" here. Per JSR-135 this event is only
            // sent when the audio device recovers from being claimed by another
            // MIDlet — never at registration. Firing it here causes Age of
            // Empires II's b.a/playerUpdate handler to set g.ck=true, which
            // triggers a hardcoded Chinese "resume game?" pause dialog.
        });

    vm.register_native("javax/microedition/media/Player",
        "removePlayerListener",
        "(Ljavax/microedition/media/PlayerListener;)V",
        [](VM&, Frame&, std::span<Slot> args) {
            g_player_listeners.erase(args[0].as_ref());
        });

    vm.register_native("javax/microedition/media/Player",
        "realize", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            fprintf(stderr, "[audio] Player.realize ref=%u\n", args[0].as_ref());
        });

    vm.register_native("javax/microedition/media/Player",
        "prefetch", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            fprintf(stderr, "[audio] Player.prefetch ref=%u\n", args[0].as_ref());
        });

    vm.register_native("javax/microedition/media/Player",
        "start", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto it = g_players.find(args[0].as_ref());
            if (it == g_players.end()) return;
            PlayerData& pd = it->second;
            int loops = (pd.loop_count == -1) ? -1 : pd.loop_count - 1;
            if (pd.is_midi) {
                bool ok = eas_music_start(pd.buf, loops);
                if (ok) {
                    pd.start_us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count();
                    // Track which Player owns the EAS hook so the audio
                    // thread can flag END_OF_MEDIA back to the right
                    // PlayerListener when the clip finishes.
                    g_eas_active_player = args[0].as_ref();
                    g_eas_eom_pending.store(NULL_REF, std::memory_order_release);
                }
                fprintf(stderr, "[audio] EAS play %s vol=%d\n",
                        ok ? "ok" : "failed", Mix_VolumeMusic(-1));
            } else if (pd.music) {
                int rc = Mix_PlayMusic(pd.music, loops);
                if (rc == 0) {
                    pd.start_us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count();
                }
                fprintf(stderr, "[audio] Mix_PlayMusic rc=%d err=%s vol=%d\n",
                        rc, rc < 0 ? Mix_GetError() : "", Mix_VolumeMusic(-1));
            } else if (pd.chunk) {
                pd.channel = Mix_PlayChannel(-1, pd.chunk, loops);
                fprintf(stderr, "[audio] Mix_PlayChannel ch=%d vol=%d\n",
                        pd.channel, Mix_Volume(pd.channel, -1));
            } else {
                fprintf(stderr, "[audio] Player.start but no music/chunk loaded\n");
            }
        });

    vm.register_native("javax/microedition/media/Player",
        "stop", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto it = g_players.find(args[0].as_ref());
            if (it == g_players.end()) return;
            PlayerData& pd = it->second;
            const char* kind = pd.is_midi ? "midi"
                             : pd.music ? "music"
                             : (pd.chunk ? "chunk" : "empty");
            fprintf(stderr, "[audio] Player.stop ref=%u %s\n", args[0].as_ref(), kind);
            if (pd.is_midi)        eas_music_stop();
            else if (pd.music)     Mix_HaltMusic();
            else if (pd.channel >= 0) Mix_HaltChannel(pd.channel);
        });

    vm.register_native("javax/microedition/media/Player",
        "close", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto it = g_players.find(args[0].as_ref());
            if (it == g_players.end()) return;
            PlayerData& pd = it->second;
            const char* kind = pd.is_midi ? "midi"
                             : pd.music ? "music"
                             : (pd.chunk ? "chunk" : "empty");
            fprintf(stderr, "[audio] Player.close ref=%u %s\n", args[0].as_ref(), kind);
            if (pd.is_midi) eas_music_stop();
            if (pd.music)   { Mix_HaltMusic(); Mix_FreeMusic(pd.music); }
            if (pd.chunk)   { if (pd.channel >= 0) Mix_HaltChannel(pd.channel); Mix_FreeChunk(pd.chunk); }
            if (pd.rw)      SDL_RWclose(pd.rw);
            g_players.erase(it);
        });

    vm.register_native("javax/microedition/media/Player",
        "deallocate", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            fprintf(stderr, "[audio] Player.deallocate ref=%u\n", args[0].as_ref());
        });

    vm.register_native("javax/microedition/media/Player",
        "setLoopCount", "(I)V",
        [](VM&, Frame&, std::span<Slot> args) {
            int n = args[1].as_int();
            fprintf(stderr, "[audio] Player.setLoopCount ref=%u n=%d\n",
                    args[0].as_ref(), n);
            auto it = g_players.find(args[0].as_ref());
            if (it != g_players.end())
                it->second.loop_count = n;
        });

    vm.register_native("javax/microedition/media/Player",
        "getState", "()I",
        [](VM&, Frame& f, std::span<Slot>) {
            f.push_int(300); // PREFETCHED
        });

    // setMediaTime(microseconds): seek the player. We honour 0 (rewind to
    // start) for both music and chunk paths via Mix_RewindMusic + reload —
    // games typically call setMediaTime(0); start() to loop a track. Non-zero
    // seeks fall through to a position seek where SDL_mixer supports it
    // (MOD/OGG); MIDI/MP3 ignore the offset and stay rewound.
    vm.register_native("javax/microedition/media/Player",
        "setMediaTime", "(J)J",
        [](VM&, Frame& f, std::span<Slot> args) {
            Slot2 s2; s2.lo = args[1].raw; s2.hi = args[2].raw;
            int64_t us = s2.as_long();
            auto it = g_players.find(args[0].as_ref());
            if (it != g_players.end()) {
                PlayerData& pd = it->second;
                if (pd.is_midi) {
                    // EAS doesn't expose a seek; mirror what we do for chunks
                    // — halt and let the next start() replay from byte 0. Most
                    // games call setMediaTime(0) + start() to loop a track,
                    // which this handles correctly.
                    eas_music_stop();
                } else if (pd.music) {
                    Mix_RewindMusic();
                    if (us > 0) Mix_SetMusicPosition((double)us / 1e6);
                } else if (pd.chunk && pd.channel >= 0) {
                    // Mix_Chunk has no seek — halt the channel; the next
                    // start() replays from the beginning.
                    Mix_HaltChannel(pd.channel);
                    pd.channel = -1;
                }
            }
            f.push_long(us);
        });
    // getMediaTime: SDL_mixer doesn't expose music playback position. Track
    // it loosely via the time we kicked Mix_PlayMusic / set via setMediaTime.
    // Good enough for games that poll-and-compare to detect end-of-track.
    vm.register_native("javax/microedition/media/Player",
        "getMediaTime", "()J",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_players.find(args[0].as_ref());
            if (it == g_players.end()) { f.push_long(-1); return; }
            PlayerData& pd = it->second;
            bool playing = pd.is_midi ? (g_eas_music && !g_eas_music->eos)
                                      : (pd.music && Mix_PlayingMusic());
            if (playing) {
                uint64_t now = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                f.push_long((int64_t)(now - pd.start_us));
            } else {
                f.push_long(-1);  // TIME_UNKNOWN
            }
        });

    // getControl("VolumeControl") → returns a VolumeControl object
    vm.register_native("javax/microedition/media/Player",
        "getControl", "(Ljava/lang/String;)Ljavax/microedition/media/Control;",
        [](VM& v, Frame& f, std::span<Slot> args) {
            // Return a VolumeControl object linked to this player
            ObjRef vc = v.new_object(
                v.loader().find_or_stub("javax/microedition/media/control/VolumeControl"));
            // Stash the player ref so setLevel can find it
            static std::unordered_map<ObjRef, ObjRef> g_vc_player;
            g_vc_player[vc] = args[0].as_ref();
            f.push_ref(vc);
        });

    vm.register_native("javax/microedition/media/control/VolumeControl",
        "setLevel", "(I)I",
        [](VM&, Frame& f, std::span<Slot> args) {
            int level = args[1].as_int(); // 0-100
            fprintf(stderr, "[audio] VolumeControl.setLevel %d\n", level);
            // Set global volume (0-128 for SDL_mixer)
            int vol = level * MIX_MAX_VOLUME / 100;
            Mix_VolumeMusic(vol);
            Mix_Volume(-1, vol); // all channels
            f.push_int(level);
        });

    vm.register_native("javax/microedition/media/control/VolumeControl",
        "getLevel", "()I",
        [](VM&, Frame& f, std::span<Slot>) {
            f.push_int(Mix_VolumeMusic(-1) * 100 / MIX_MAX_VOLUME);
        });
    vm.register_native("javax/microedition/media/control/VolumeControl",
        "setMute", "(Z)V",
        [](VM&, Frame&, std::span<Slot> args) {
            int vol = args[1].as_int() != 0 ? 0 : MIX_MAX_VOLUME;
            Mix_VolumeMusic(vol);
            Mix_Volume(-1, vol);
        });
    vm.register_native("javax/microedition/media/control/VolumeControl",
        "isMuted", "()Z",
        [](VM&, Frame& f, std::span<Slot>) {
            f.push_int(Mix_VolumeMusic(-1) == 0 ? 1 : 0);
        });

    vm.register_native("javax/microedition/media/Player",
        "getDuration", "()J",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_players.find(args[0].as_ref());
            if (it == g_players.end()) { f.push_long(-1); return; }
            PlayerData& pd = it->second;
            if (pd.duration_us < 0 && pd.music) {
                // SDL_mixer 2.6+: Mix_MusicDuration returns seconds, -1 if
                // not supported by the format. Cache so we only ask once.
                double secs = Mix_MusicDuration(pd.music);
                pd.duration_us = secs > 0 ? (int64_t)(secs * 1e6) : -1;
            }
            f.push_long(pd.duration_us);
        });

    // ── com.nokia.mid.sound.Sound ─────────────────────────────────────────────
    // Pre-MMAPI Nokia sound API (JSR-37, ships on Series 30/40 phones). Format
    // codes: FORMAT_TONE=1 (Smart Messaging tone), FORMAT_WAV=5, plus a few
    // vendor-specific ints. Most modern jars feeding Sound at runtime use
    // type=1 (built-in tone byte stream) but some pass plain WAV/MIDI. We
    // detect by signature so type code is just a fallback hint.
    struct NokiaSound {
        Mix_Music* music = nullptr;
        Mix_Chunk* chunk = nullptr;
        bool is_midi = false;
        int channel = -1;
        SDL_RWops* rw = nullptr;
        std::vector<uint8_t> buf;
    };
    static std::unordered_map<ObjRef, NokiaSound> g_nokia_sounds;

    // Shared body for both Sound.<init>([BI)V and Sound.init([BI)V — Nokia
    // games re-init the same Sound instance to swap effects without
    // allocating, so init() needs to do the same setup as the ctor.
    //
    // Routing:
    //   • RIFF (WAV) → SDL_mixer
    //   • everything else → Sonivox EAS at play() time. EAS can decode
    //     SMF/MIDI, OTT (Nokia Smart Messaging Tone, hdr ~0x02 0x4a 0x3a),
    //     iMelody, RTTTL, and XMF. Treating any non-WAV blob as
    //     EAS-playable matches what real Nokia handsets did and unblocks
    //     Gameloft titles whose SFX are OTT, not MIDI.
    auto nokia_sound_assign = [ensure_mixer](VM& v, ObjRef self, ObjRef arr_ref) {
        HeapObject* arr = v.heap().deref(arr_ref);
        if (!arr) { g_nokia_sounds[self] = {}; return; }
        ensure_mixer();
        NokiaSound s;
        s.buf.assign((uint8_t*)arr->array_bytes(),
                     (uint8_t*)arr->array_bytes() + arr->array_length());
        s.rw = SDL_RWFromConstMem(s.buf.data(), (int)s.buf.size());
        bool is_wav = s.buf.size() >= 4 && s.buf[0] == 'R' &&
                      s.buf[1] == 'I' && s.buf[2] == 'F' && s.buf[3] == 'F';
        if (is_wav) {
            s.chunk = Mix_LoadWAV_RW(s.rw, 0);
        } else {
            // MIDI, OTT, iMelody, RTTTL — let EAS handle whichever it is.
            s.is_midi = true;
        }
        g_nokia_sounds[self] = std::move(s);
    };

    vm.register_native("com/nokia/mid/sound/Sound", "<init>", "([BI)V",
        [nokia_sound_assign](VM& v, Frame&, std::span<Slot> args) {
            nokia_sound_assign(v, args[0].as_ref(), args[1].as_ref());
        });
    // Game-driven re-init: replaces the current sound's data without
    // allocating a new Sound. Without this, only the very first sound
    // played per Sound instance is audible and every subsequent track
    // is silent. (Assassin's Creed loops one Sound for every SFX.)
    vm.register_native("com/nokia/mid/sound/Sound", "init", "([BI)V",
        [nokia_sound_assign](VM& v, Frame&, std::span<Slot> args) {
            nokia_sound_assign(v, args[0].as_ref(), args[1].as_ref());
        });

    // getState() per Nokia spec: 0=PLAYING, 1=STOPPED, 3=UNINITIALIZED.
    // We approximate by checking the mixer/EAS state; not perfectly
    // accurate per-instance (Mix_PlayingMusic is global), but enough
    // for poll-and-wait patterns most games use.
    vm.register_native("com/nokia/mid/sound/Sound", "getState", "()I",
        [](VM&, Frame& f, std::span<Slot> args) {
            auto it = g_nokia_sounds.find(args[0].as_ref());
            if (it == g_nokia_sounds.end()) { f.push_int(3); return; }
            const NokiaSound& s = it->second;
            bool playing =
                (s.is_midi && g_eas_music && !g_eas_music->eos) ||
                (s.music && Mix_PlayingMusic()) ||
                (s.channel >= 0 && Mix_Playing(s.channel));
            f.push_int(playing ? 0 : 1);
        });

    // setGain(int): 0..255 per Nokia. Map to SDL_mixer's 0..128 scale and
    // apply globally — per-channel scaling would require tracking each
    // sound's gain through play()/stop(), which most games don't need.
    vm.register_native("com/nokia/mid/sound/Sound", "setGain", "(I)V",
        [](VM&, Frame&, std::span<Slot> args) {
            int g = args[1].as_int();
            if (g < 0) g = 0; if (g > 255) g = 255;
            int sdl_vol = g * MIX_MAX_VOLUME / 255;
            Mix_VolumeMusic(sdl_vol);
            Mix_Volume(-1, sdl_vol);
        });
    vm.register_native("com/nokia/mid/sound/Sound", "getGain", "()I",
        [](VM&, Frame& f, std::span<Slot>) {
            int v = Mix_VolumeMusic(-1);
            f.push_int(v * 255 / MIX_MAX_VOLUME);
        });
    vm.register_native("com/nokia/mid/sound/Sound", "play", "(I)V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto it = g_nokia_sounds.find(args[0].as_ref());
            if (it == g_nokia_sounds.end()) return;
            int loops_arg = args[1].as_int();   // 0 = infinite, 1 = once
            int loops = (loops_arg == 0) ? -1 : loops_arg - 1;
            const auto& s = it->second;
            const char* kind = s.is_midi ? "midi" :
                               s.chunk   ? "wav"  :
                               s.buf.empty() ? "empty" : "tone-or-unknown";
            fprintf(stderr,
                "[audio] NokiaSound.play kind=%s size=%zu hdr=%02x%02x%02x%02x\n",
                kind, s.buf.size(),
                s.buf.size() > 0 ? s.buf[0] : 0,
                s.buf.size() > 1 ? s.buf[1] : 0,
                s.buf.size() > 2 ? s.buf[2] : 0,
                s.buf.size() > 3 ? s.buf[3] : 0);
            if (s.is_midi) {
                eas_music_start(s.buf, loops);
                // Same EAS hook backs both MMAPI Player and Nokia Sound;
                // mark this Sound as the current EOM target so the audio
                // thread's eos flag dispatches to its SoundListener.
                g_eas_active_player = args[0].as_ref();
                g_eas_eom_pending.store(NULL_REF, std::memory_order_release);
            }
            else if (s.music) Mix_PlayMusic(s.music, loops);
            else if (s.chunk)
                it->second.channel = Mix_PlayChannel(-1, s.chunk, loops);
        });
    vm.register_native("com/nokia/mid/sound/Sound", "stop", "()V",
        [](VM&, Frame&, std::span<Slot> args) {
            auto it = g_nokia_sounds.find(args[0].as_ref());
            if (it == g_nokia_sounds.end()) return;
            if (it->second.is_midi) eas_music_stop();
            else if (it->second.music) Mix_HaltMusic();
            else if (it->second.channel >= 0) Mix_HaltChannel(it->second.channel);
        });
    // Nokia Sound.setSoundListener — store for SOUND_STOPPED dispatch on EOM.
    // Without this the listener was auto-stubbed as a no-op and games that
    // chain music tracks via the listener (Harry Potter 3 per J2ME-Loader
    // commit 12a05b7) silently stop after the first clip.
    vm.register_native("com/nokia/mid/sound/Sound",
        "setSoundListener", "(Lcom/nokia/mid/sound/SoundListener;)V",
        [](VM&, Frame&, std::span<Slot> args) {
            ObjRef sound    = args[0].as_ref();
            ObjRef listener = args[1].as_ref();
            if (listener == NULL_REF) g_nokia_sound_listeners.erase(sound);
            else                      g_nokia_sound_listeners[sound] = listener;
        });

    // VideoControl — MIDP 2.1 MMAPI. We don't decode video, so stub all the
    // common methods so games probing for VideoControl get usable defaults
    // instead of "Unimplemented native".
    vm.register_stub("javax/microedition/media/control/VideoControl",
        "initDisplayMode", "(ILjava/lang/Object;)Ljava/lang/Object;",
        "no video backend; return the Displayable arg or null",
        [](VM&, Frame& f, std::span<Slot> args) {
            // Spec: mode 1 (USE_DIRECT_VIDEO) gets a Canvas arg and returns
            // nothing meaningful. Mode 0 (USE_GUI_PRIMITIVE) returns an Item.
            // Echo the arg for mode 1, null for mode 0.
            int mode = args[1].as_int();
            f.push_ref(mode == 1 ? args[2].as_ref() : NULL_REF);
        });
    vm.register_stub("javax/microedition/media/control/VideoControl",
        "setVisible", "(Z)V",
        "no video backend; visibility ignored",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_stub("javax/microedition/media/control/VideoControl",
        "setDisplayLocation", "(II)V",
        "no video backend; location ignored",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_stub("javax/microedition/media/control/VideoControl",
        "setDisplaySize", "(II)V",
        "no video backend; size ignored",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_stub("javax/microedition/media/control/VideoControl",
        "setDisplayFullScreen", "(Z)V",
        "no video backend",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_stub("javax/microedition/media/control/VideoControl",
        "getDisplayWidth", "()I",
        "no video backend; 0",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(0); });
    vm.register_stub("javax/microedition/media/control/VideoControl",
        "getDisplayHeight", "()I",
        "no video backend; 0",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(0); });

    // CommandListener interface — bytecode at the call site uses invokeinterface
    // CommandListener.commandAction. Spec-callback method; games' impls always
    // override. Register a no-op so super-call-chains don't auto-stub-noise.
    vm.register_noop("javax/microedition/lcdui/CommandListener",
        "commandAction",
        "(Ljavax/microedition/lcdui/Command;Ljavax/microedition/lcdui/Displayable;)V",
        "interface base — game's impl always overrides",
        [](VM&, Frame&, std::span<Slot>) {});

    // ── BIOS LFImpl leaf natives ──────────────────────────────────────────────
    // phoneME's javax.microedition.lcdui.*LFImpl classes route through these
    // private native leaves for platform-side rendering. A "native resource
    // ID" (NRID) is an int handle the framework uses to refer to a created
    // widget. We return monotonic IDs and do no real work — paint goes
    // through our Graphics natives instead. These were originally registered
    // as stubs (which log every call); promoted to native no-ops once the
    // behaviour was confirmed correct against the BIOS jar.
    static int32_t g_nrid = 1;
    auto next_nrid = []() -> int32_t { return g_nrid++; };

    // DisplayableLFImpl: class init, destroy, title/ticker setters
    vm.register_native("javax/microedition/lcdui/DisplayableLFImpl",
        "initialize0", "()V",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("javax/microedition/lcdui/DisplayableLFImpl",
        "finalize", "()V",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("javax/microedition/lcdui/DisplayableLFImpl",
        "deleteNativeResource0", "(I)V",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("javax/microedition/lcdui/DisplayableLFImpl",
        "setTitle0", "(ILjava/lang/String;)V",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("javax/microedition/lcdui/DisplayableLFImpl",
        "setTicker0", "(ILjava/lang/String;)V",
        [](VM&, Frame&, std::span<Slot>) {});

    // CanvasLFImpl: one createNativeResource0 call per Canvas
    vm.register_native("javax/microedition/lcdui/CanvasLFImpl",
        "createNativeResource0",
        "(Ljava/lang/String;Ljava/lang/String;)I",
        [next_nrid](VM&, Frame& f, std::span<Slot>) { f.push_int(next_nrid()); });

    // FormLFImpl: scroll/viewport/item-focus plumbing
    vm.register_native("javax/microedition/lcdui/FormLFImpl",
        "createNativeResource0",
        "(Ljava/lang/String;Ljava/lang/String;)I",
        [next_nrid](VM&, Frame& f, std::span<Slot>) { f.push_int(next_nrid()); });
    vm.register_native("javax/microedition/lcdui/FormLFImpl",
        "showNativeResource0", "(IIII)V",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("javax/microedition/lcdui/FormLFImpl",
        "setCurrentItem0", "(III)V",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("javax/microedition/lcdui/FormLFImpl",
        "getScrollPosition0", "()I",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(0); });
    vm.register_native("javax/microedition/lcdui/FormLFImpl",
        "setScrollPosition0", "(I)V",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("javax/microedition/lcdui/FormLFImpl",
        "getViewportHeight0", "()I",
        [](VM&, Frame& f, std::span<Slot>) {
            extern int g_screen_h; f.push_int(g_screen_h);
        });

    // AlertLFImpl: popup dialog
    vm.register_native("javax/microedition/lcdui/AlertLFImpl",
        "createNativeResource0",
        "(Ljava/lang/String;Ljava/lang/String;I)I",
        [next_nrid](VM&, Frame& f, std::span<Slot>) { f.push_int(next_nrid()); });
    vm.register_native("javax/microedition/lcdui/AlertLFImpl",
        "showNativeResource0", "(I)V",
        [](VM&, Frame&, std::span<Slot>) {});
    vm.register_native("javax/microedition/lcdui/AlertLFImpl",
        "setNativeContents0",
        "(ILjavax/microedition/lcdui/ImageData;[ILjava/lang/String;)Z",
        [](VM&, Frame& f, std::span<Slot>) { f.push_int(0); });

    // ── GC root source ───────────────────────────────────────────────────────
    // Mark the keys (Java objects we still hold native data for) and any
    // ObjRef values stored alongside them.
    vm.heap().register_root_source([](const Heap::MarkFn& mark) {
        for (auto& kv : g_alerts)         { mark(kv.first); }
        for (auto& kv : g_streams)        { mark(kv.first); }
        for (auto& kv : g_string_buffers) { mark(kv.first); }
        for (auto& kv : g_integers)       { mark(kv.first); }
        for (auto& kv : g_hashtables) {
            mark(kv.first);
            for (auto& pair : kv.second) { mark(pair.first); mark(pair.second); }
        }
        for (auto& kv : g_vectors) {
            mark(kv.first);
            for (ObjRef r : kv.second) mark(r);
        }
        for (auto& kv : g_command_listeners) { mark(kv.first); mark(kv.second); }
    });

    // ── GC sweep callback ────────────────────────────────────────────────────
    // Drop native state for any ObjRef the heap has just freed. Runs on every
    // sweep cycle. Today most keys above are also roots (so an entry can only
    // be dropped if it was un-rooted by something else); the callback exists
    // so map invariants can't drift if pinning is later relaxed.
    vm.heap().register_sweep_callback([](ObjRef r) {
        g_alerts.erase(r);
        g_streams.erase(r);
        g_string_buffers.erase(r);
        g_integers.erase(r);
        g_hashtables.erase(r);
        g_vectors.erase(r);
        g_command_listeners.erase(r);
        g_player_listeners.erase(r);
        g_nokia_sound_listeners.erase(r);
        g_lists.erase(r);
        g_recordstore_names.erase(r);
    });
}
