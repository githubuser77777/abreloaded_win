// Android AAudio (libaaudio.so) for Unity 6's FMOD, backed by SDL2 audio.
//
// FMOD dlopen()s libaaudio.so and resolves its entry points with dlsym; without
// them its output init fails (FMOD error 60) and the game is silent. A stream
// with a data callback is driven from SDL's audio thread, which calls FMOD's
// (guest) callback through the JIT; a stream without one is fed through
// AAudioStream_write into SDL's queue.
#include "bionic.h"

#include <windows.h>

#include <SDL.h>

#include <algorithm>
#include <atomic>
#include <mutex>

namespace abr {

s64 clock_now_ns(int clock);

namespace {

constexpr s32 AAUDIO_OK = 0, AAUDIO_ERROR_ILLEGAL_ARGUMENT = -898, AAUDIO_ERROR_INTERNAL = -896,
              AAUDIO_ERROR_INVALID_STATE = -895, AAUDIO_ERROR_UNIMPLEMENTED = -890;
constexpr s32 FORMAT_UNSPECIFIED = 0, FORMAT_I16 = 1, FORMAT_FLOAT = 2;
constexpr s32 DIRECTION_OUTPUT = 0;
constexpr s32 STATE_OPEN = 2, STATE_STARTED = 4, STATE_PAUSED = 6, STATE_FLUSHED = 8, STATE_STOPPED = 10,
              STATE_CLOSED = 12;
constexpr s32 CALLBACK_RESULT_STOP = 1;

struct Builder {
    s32 rate = 0, channels = 0, format = FORMAT_UNSPECIFIED, direction = DIRECTION_OUTPUT, burst = 0, capacity = 0;
    u64 data_cb = 0, data_user = 0, error_cb = 0, error_user = 0;
};

struct Stream {
    Builder cfg;
    SDL_AudioDeviceID dev = 0;
    std::atomic<s32> state{STATE_OPEN};
    std::atomic<s64> frames_written{0}, frames_read{0};
    s32 frame_bytes = 0;
    s32 buffer_size = 0;
};

FILE* g_dump_file = nullptr;  // --audio-dump: raw mixed output for diagnostics

void SDLCALL sdl_callback(void* ud, Uint8* out, int len) {
    auto* s = static_cast<Stream*>(ud);
    const s32 frames = len / s->frame_bytes;
    if (s->state.load() != STATE_STARTED || !s->cfg.data_cb) {
        std::memset(out, 0, static_cast<size_t>(len));
        return;
    }
    static thread_local bool named = false;
    if (!named) {
        std::snprintf(cpu::self()->name, sizeof cpu::self()->name, "SDL audio");
        named = true;
    }
    s32 r = static_cast<s32>(cpu::call(s->cfg.data_cb, {gaddr(s), s->cfg.data_user, gaddr(out), static_cast<u64>(frames)}));
    if (r == CALLBACK_RESULT_STOP) s->state = STATE_STOPPED;
    s->frames_read += frames;
    s->frames_written += frames;
    if (g_dump_file) std::fwrite(out, 1, static_cast<size_t>(len), g_dump_file);
}

// ---- builder -------------------------------------------------------------------------
s32 aa_create_builder(u64 out) {
    if (!out) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    *gptr<u64>(out) = gaddr(new Builder());
    return AAUDIO_OK;
}
s32 b_delete(u64 b) {
    delete gptr<Builder>(b);
    return AAUDIO_OK;
}
void b_rate(u64 b, s32 v) { gptr<Builder>(b)->rate = v; }
void b_channels(u64 b, s32 v) { gptr<Builder>(b)->channels = v; }
void b_format(u64 b, s32 v) { gptr<Builder>(b)->format = v; }
void b_direction(u64 b, s32 v) { gptr<Builder>(b)->direction = v; }
void b_burst(u64 b, s32 v) { gptr<Builder>(b)->burst = v; }
void b_capacity(u64 b, s32 v) { gptr<Builder>(b)->capacity = v; }
void b_data_cb(u64 b, u64 cb, u64 u) {
    gptr<Builder>(b)->data_cb = cb;
    gptr<Builder>(b)->data_user = u;
}
void b_error_cb(u64 b, u64 cb, u64 u) {
    gptr<Builder>(b)->error_cb = cb;
    gptr<Builder>(b)->error_user = u;
}

s32 b_open(u64 bp, u64 out) {
    Builder* b = gptr<Builder>(bp);
    if (!b || !out) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    if (b->direction != DIRECTION_OUTPUT) {
        logf("[aaudio] input stream requested; not supported\n");
        return AAUDIO_ERROR_UNIMPLEMENTED;
    }
    auto* s = new Stream();
    s->cfg = *b;
    if (s->cfg.rate <= 0) s->cfg.rate = 48000;
    if (s->cfg.channels <= 0) s->cfg.channels = 2;
    if (s->cfg.format == FORMAT_UNSPECIFIED) s->cfg.format = FORMAT_FLOAT;
    if (s->cfg.burst <= 0) s->cfg.burst = 512;
    if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO)) SDL_InitSubSystem(SDL_INIT_AUDIO);
    SDL_AudioSpec want{}, have{};
    want.freq = s->cfg.rate;
    want.channels = static_cast<Uint8>(s->cfg.channels);
    want.format = s->cfg.format == FORMAT_I16 ? AUDIO_S16SYS : AUDIO_F32SYS;
    // Emulated mixing has more jitter than native code; use a slightly larger period.
    want.samples = static_cast<Uint16>(std::max(s->cfg.burst, 1024));
    want.callback = s->cfg.data_cb ? &sdl_callback : nullptr;
    want.userdata = s;
    s->dev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (!s->dev) {
        logf("[aaudio] SDL_OpenAudioDevice failed: %s\n", SDL_GetError());
        delete s;
        return AAUDIO_ERROR_INTERNAL;
    }
    s->cfg.burst = have.samples;
    s->frame_bytes = s->cfg.channels * (s->cfg.format == FORMAT_I16 ? 2 : 4);
    s->buffer_size = s->cfg.burst * 2;
    if (s->cfg.capacity < s->buffer_size) s->cfg.capacity = s->cfg.burst * 4;
    *gptr<u64>(out) = gaddr(s);
    logf("[aaudio] opened %d Hz, %d ch, %s, %d frames/period, %s mode\n", s->cfg.rate, s->cfg.channels,
         s->cfg.format == FORMAT_I16 ? "s16" : "f32", s->cfg.burst, s->cfg.data_cb ? "callback" : "write");
    return AAUDIO_OK;
}

// ---- stream ----------------------------------------------------------------------------
Stream* st(u64 p) { return gptr<Stream>(p); }
s32 st_start(u64 p) {
    if (!st(p)) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    st(p)->state = STATE_STARTED;
    SDL_PauseAudioDevice(st(p)->dev, 0);
    return AAUDIO_OK;
}
s32 st_pause(u64 p) {
    if (!st(p)) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    SDL_PauseAudioDevice(st(p)->dev, 1);
    st(p)->state = STATE_PAUSED;
    return AAUDIO_OK;
}
s32 st_flush(u64 p) {
    if (!st(p)) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    if (!st(p)->cfg.data_cb) SDL_ClearQueuedAudio(st(p)->dev);
    st(p)->state = STATE_FLUSHED;
    return AAUDIO_OK;
}
s32 st_stop(u64 p) {
    if (!st(p)) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    SDL_PauseAudioDevice(st(p)->dev, 1);
    st(p)->state = STATE_STOPPED;
    return AAUDIO_OK;
}
s32 st_close(u64 p) {
    Stream* s = st(p);
    if (!s) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    s->state = STATE_CLOSED;
    SDL_CloseAudioDevice(s->dev);  // waits for an in-flight callback
    delete s;
    return AAUDIO_OK;
}
s32 st_write(u64 p, u64 buf, s32 frames, s64 timeout_ns) {
    Stream* s = st(p);
    if (!s || !buf || frames < 0) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    if (s->cfg.data_cb) return AAUDIO_ERROR_INVALID_STATE;
    const Uint32 limit = static_cast<Uint32>(s->buffer_size * s->frame_bytes);
    s64 start = clock_now_ns(1);
    while (SDL_GetQueuedAudioSize(s->dev) > limit) {
        if (timeout_ns <= 0 || clock_now_ns(1) - start >= timeout_ns) return 0;
        Sleep(1);
    }
    SDL_QueueAudio(s->dev, gptr<void>(buf), static_cast<Uint32>(frames * s->frame_bytes));
    s->frames_written += frames;
    return frames;
}
s32 st_wait_state(u64 p, s32, u64 next, s64) {
    if (!st(p)) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    if (next) *gptr<s32>(next) = st(p)->state.load();
    return AAUDIO_OK;
}
s32 st_set_buffer(u64 p, s32 frames) {
    Stream* s = st(p);
    if (!s) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    frames = std::clamp(frames, s->cfg.burst, s->cfg.capacity);
    s->buffer_size = frames;
    return frames;
}
s32 st_timestamp(u64 p, s32, u64 pos, u64 ns) {
    Stream* s = st(p);
    if (!s) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    if (s->state.load() != STATE_STARTED) return AAUDIO_ERROR_INVALID_STATE;
    if (pos) *gptr<s64>(pos) = s->frames_read.load();
    if (ns) *gptr<s64>(ns) = clock_now_ns(1);
    return AAUDIO_OK;
}
s32 st_rate(u64 p) { return st(p) ? st(p)->cfg.rate : 0; }
s32 st_channels(u64 p) { return st(p) ? st(p)->cfg.channels : 0; }
s32 st_format(u64 p) { return st(p) ? st(p)->cfg.format : 0; }
s32 st_burst(u64 p) { return st(p) ? st(p)->cfg.burst : 0; }
s32 st_buffer(u64 p) { return st(p) ? st(p)->buffer_size : 0; }
s32 st_capacity(u64 p) { return st(p) ? st(p)->cfg.capacity : 0; }
s32 st_state(u64 p) { return st(p) ? st(p)->state.load() : 0; }
s32 st_direction(u64) { return DIRECTION_OUTPUT; }
s64 st_written(u64 p) { return st(p) ? st(p)->frames_written.load() : 0; }
s64 st_read(u64 p) { return st(p) ? st(p)->frames_read.load() : 0; }
u64 convert_result(s32 r) {
    static char ok[] = "AAUDIO_OK", err[] = "AAUDIO_ERROR";
    return gaddr(r == AAUDIO_OK ? ok : err);
}
u64 convert_state(s32) {
    static char s[] = "AAUDIO_STREAM_STATE";
    return gaddr(s);
}
void aa_noop() {}
s64 aa_ret0() { return 0; }

}  // namespace

void set_audio_dump(const std::string& path) {
    g_dump_file = _wfopen(std::wstring(path.begin(), path.end()).c_str(), L"wb");
}

// Optional AAudio attributes (usage, content type, sharing/performance mode,
// session, policies...) do not affect SDL output: setters are no-ops and getters
// report 0 ("unspecified"). Called by dlsym for AAudio names it does not know.
u64 aaudio_fallback(const std::string& name) {
    if (name.rfind("AAudio", 0) != 0) return 0;
    bool setter = name.rfind("AAudioStreamBuilder_set", 0) == 0;
    if (setter) imports::add_fn<aa_noop>(name.c_str());
    else imports::add_fn<aa_ret0>(name.c_str());
    ABR_TRACE("audio", "[aaudio] dlsym(%s) -> %s\n", name.c_str(), setter ? "no-op" : "0");
    return imports::resolve(name);
}

void register_audio() {
    ABR_REG("AAudio_createStreamBuilder", aa_create_builder);
    ABR_REG("AAudio_convertResultToText", convert_result);
    ABR_REG("AAudio_convertStreamStateToText", convert_state);
    ABR_REG("AAudioStreamBuilder_delete", b_delete);
    ABR_REG("AAudioStreamBuilder_openStream", b_open);
    ABR_REG("AAudioStreamBuilder_setSampleRate", b_rate);
    ABR_REG("AAudioStreamBuilder_setChannelCount", b_channels);
    ABR_REG("AAudioStreamBuilder_setSamplesPerFrame", b_channels);
    ABR_REG("AAudioStreamBuilder_setFormat", b_format);
    ABR_REG("AAudioStreamBuilder_setDirection", b_direction);
    ABR_REG("AAudioStreamBuilder_setFramesPerDataCallback", b_burst);
    ABR_REG("AAudioStreamBuilder_setBufferCapacityInFrames", b_capacity);
    ABR_REG("AAudioStreamBuilder_setDataCallback", b_data_cb);
    ABR_REG("AAudioStreamBuilder_setErrorCallback", b_error_cb);
    ABR_REG("AAudioStream_requestStart", st_start);
    ABR_REG("AAudioStream_requestPause", st_pause);
    ABR_REG("AAudioStream_requestFlush", st_flush);
    ABR_REG("AAudioStream_requestStop", st_stop);
    ABR_REG("AAudioStream_close", st_close);
    ABR_REG("AAudioStream_release", aa_ret0);
    ABR_REG("AAudioStream_write", st_write);
    ABR_REG("AAudioStream_waitForStateChange", st_wait_state);
    ABR_REG("AAudioStream_setBufferSizeInFrames", st_set_buffer);
    ABR_REG("AAudioStream_getTimestamp", st_timestamp);
    ABR_REG("AAudioStream_getSampleRate", st_rate);
    ABR_REG("AAudioStream_getChannelCount", st_channels);
    ABR_REG("AAudioStream_getSamplesPerFrame", st_channels);
    ABR_REG("AAudioStream_getFormat", st_format);
    ABR_REG("AAudioStream_getFramesPerBurst", st_burst);
    ABR_REG("AAudioStream_getFramesPerDataCallback", st_burst);
    ABR_REG("AAudioStream_getBufferSizeInFrames", st_buffer);
    ABR_REG("AAudioStream_getBufferCapacityInFrames", st_capacity);
    ABR_REG("AAudioStream_getState", st_state);
    ABR_REG("AAudioStream_getDirection", st_direction);
    ABR_REG("AAudioStream_getFramesWritten", st_written);
    ABR_REG("AAudioStream_getFramesRead", st_read);
}

}  // namespace abr
