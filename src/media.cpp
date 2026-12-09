// libmediandk (AMediaExtractor / AMediaCodec / AMediaFormat / AMediaDataSource) on Windows
// Media Foundation.
//
// Decoding happens in the extractor: an IMFSourceReader demuxes *and* decodes the selected
// tracks (video -> tightly packed NV12, audio -> 16-bit PCM). Each "sample" handed to the guest
// is therefore already a decoded frame, and AMediaCodec is a pass-through queue that returns
// queued input buffers as output buffers. Unity's buffer-mode decoder path
// (COLOR_FormatYUV420SemiPlanar + stride/slice-height) consumes that directly.
#include "bionic.h"
#include "memory.h"

#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <shlwapi.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <variant>
#include <vector>

namespace abr {

namespace fs {
s64 pread_fd(int fd, void* buf, u64 len, s64 off);
int open_guest(const std::string& gpath, int flags);
int close_fd(int fd);
s64 size_fd(int fd);
}  // namespace fs

namespace {

constexpr s32 AMEDIA_OK = 0, AMEDIA_ERROR_UNKNOWN = -10000, AMEDIA_ERROR_MALFORMED = -10001,
              AMEDIA_ERROR_UNSUPPORTED = -10002, AMEDIA_ERROR_INVALID_PARAMETER = -10004;
constexpr s64 INFO_TRY_AGAIN_LATER = -1, INFO_OUTPUT_FORMAT_CHANGED = -2;
constexpr u32 BUFFER_FLAG_CODEC_CONFIG = 2;
constexpr s32 COLOR_FormatYUV420SemiPlanar = 21;

template <class T>
void release(T*& p) {
    if (p) p->Release(), p = nullptr;
}

bool mf_ready() {
    static bool ok = [] {
        HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
        if (FAILED(hr)) logf("[media] MFStartup failed: 0x%08lx\n", hr);
        return SUCCEEDED(hr);
    }();
    thread_local bool com = [] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // RPC_E_CHANGED_MODE is fine too
        return true;
    }();
    (void)com;
    return ok;
}

// ---- AMediaFormat -------------------------------------------------------------------------
struct Format {
    std::mutex m;
    std::map<std::string, std::variant<s32, s64, float, std::string>> kv;
    Format() = default;
    Format(const Format& o) : kv(o.kv) {}
    std::string describe() {
        std::string s;
        for (auto& [k, v] : kv) {
            s += k + "=";
            if (auto* i = std::get_if<s32>(&v)) s += std::to_string(*i);
            else if (auto* l = std::get_if<s64>(&v)) s += std::to_string(*l);
            else if (auto* f = std::get_if<float>(&v)) s += std::to_string(*f);
            else s += std::get<std::string>(v);
            s += " ";
        }
        return s;
    }
};
Format* fmt(u64 p) { return gptr<Format>(p); }

bool f_get_i32(u64 f, u64 name, u64 out) {
    if (!f || !name) return false;
    std::lock_guard lk(fmt(f)->m);
    auto it = fmt(f)->kv.find(gstr(name));
    s32 v;
    if (it == fmt(f)->kv.end()) return false;
    if (auto* i = std::get_if<s32>(&it->second)) v = *i;
    else if (auto* l = std::get_if<s64>(&it->second)) v = static_cast<s32>(*l);
    else return false;
    if (out) *gptr<s32>(out) = v;
    return true;
}
bool f_get_i64(u64 f, u64 name, u64 out) {
    if (!f || !name) return false;
    std::lock_guard lk(fmt(f)->m);
    auto it = fmt(f)->kv.find(gstr(name));
    s64 v;
    if (it == fmt(f)->kv.end()) return false;
    if (auto* l = std::get_if<s64>(&it->second)) v = *l;
    else if (auto* i = std::get_if<s32>(&it->second)) v = *i;
    else return false;
    if (out) *gptr<s64>(out) = v;
    return true;
}
bool f_get_float(u64 f, u64 name, u64 out) {
    if (!f || !name) return false;
    std::lock_guard lk(fmt(f)->m);
    auto it = fmt(f)->kv.find(gstr(name));
    float v;
    if (it == fmt(f)->kv.end()) return false;
    if (auto* x = std::get_if<float>(&it->second)) v = *x;
    else if (auto* i = std::get_if<s32>(&it->second)) v = static_cast<float>(*i);
    else return false;
    if (out) *gptr<float>(out) = v;
    return true;
}
bool f_get_string(u64 f, u64 name, u64 out) {
    if (!f || !name) return false;
    std::lock_guard lk(fmt(f)->m);
    auto it = fmt(f)->kv.find(gstr(name));
    if (it == fmt(f)->kv.end()) return false;
    auto* s = std::get_if<std::string>(&it->second);
    if (!s) return false;
    if (out) *gptr<u64>(out) = gaddr(s->c_str());
    return true;
}
void f_set_i32(u64 f, u64 name, s32 v) {
    if (!f || !name) return;
    ABR_TRACE("media", "[media] AMediaFormat_setInt32(%s, %d)\n", gstr(name), v);
    std::lock_guard lk(fmt(f)->m);
    fmt(f)->kv[gstr(name)] = v;
}
u64 f_new() { return gaddr(new Format()); }
s32 f_delete(u64 f) {
    delete fmt(f);
    return AMEDIA_OK;
}

// ---- AMediaDataSource -----------------------------------------------------------------------
struct DataSource {
    u64 user = 0, read_at = 0, get_size = 0, close = 0;
};
DataSource* ds(u64 p) { return gptr<DataSource>(p); }
u64 ds_new() { return gaddr(new DataSource()); }
void ds_delete(u64 p) { delete ds(p); }
void ds_set_user(u64 p, u64 u) { ds(p)->user = u; }
void ds_set_read_at(u64 p, u64 f) { ds(p)->read_at = f; }
void ds_set_get_size(u64 p, u64 f) { ds(p)->get_size = f; }
void ds_set_close(u64 p, u64 f) { ds(p)->close = f; }

// ---- AMediaExtractor -------------------------------------------------------------------------
struct Track {
    DWORD stream = 0;
    bool video = false, usable = false;
    Format format;
    u32 coded_w = 0, coded_h = 0, width = 0, height = 0;  // video output geometry
    bool selected = false, ended = false;
};

struct Extractor {
    std::mutex m;
    std::vector<u8> data;
    IMFSourceReader* reader = nullptr;
    std::vector<Track> tracks;
    bool have = false, eos = false;
    int cur_track = -1;
    s64 cur_time = 0;
    std::vector<u8> cur;
    ~Extractor() { release(reader); }
};
Extractor* ex(u64 p) { return gptr<Extractor>(p); }

std::string guid_name(const GUID& g) {
    if (g == MFVideoFormat_H264) return "video/avc";
    if (g == MFVideoFormat_HEVC) return "video/hevc";
    if (g == MFVideoFormat_VP90) return "video/x-vnd.on2.vp9";
    if (g == MFVideoFormat_MP4V) return "video/mp4v-es";
    if (g == MFAudioFormat_AAC) return "audio/mp4a-latm";
    if (g == MFAudioFormat_MP3) return "audio/mpeg";
    if (g == MFAudioFormat_Opus) return "audio/opus";
    return "application/octet-stream";
}

void read_video_geometry(Track& t, IMFMediaType* type) {
    UINT32 w = 0, h = 0;
    MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &w, &h);
    t.coded_w = w;
    t.coded_h = h;
    MFVideoArea area{};
    if (SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof area, nullptr)) &&
        area.Area.cx > 0 && area.Area.cy > 0 && area.OffsetX.value == 0 && area.OffsetY.value == 0) {
        w = static_cast<u32>(area.Area.cx);
        h = static_cast<u32>(area.Area.cy);
    }
    t.width = w & ~1u;
    t.height = h & ~1u;
}

bool open_reader(Extractor& e) {
    if (!mf_ready()) return false;
    IStream* stream = SHCreateMemStream(e.data.data(), static_cast<UINT>(e.data.size()));
    if (!stream) return false;
    IMFByteStream* bs = nullptr;
    HRESULT hr = MFCreateMFByteStreamOnStream(stream, &bs);
    stream->Release();
    if (FAILED(hr)) return false;
    IMFAttributes* bs_attr = nullptr;
    if (SUCCEEDED(bs->QueryInterface(IID_PPV_ARGS(&bs_attr)))) {
        bs_attr->SetString(MF_BYTESTREAM_CONTENT_TYPE, L"video/mp4");
        bs_attr->Release();
    }
    IMFAttributes* attr = nullptr;
    MFCreateAttributes(&attr, 2);
    attr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    hr = MFCreateSourceReaderFromByteStream(bs, attr, &e.reader);
    attr->Release();
    bs->Release();
    if (FAILED(hr)) {
        logf("[media] MFCreateSourceReaderFromByteStream failed: 0x%08lx\n", hr);
        return false;
    }
    s64 duration_us = 0;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (SUCCEEDED(e.reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv)) &&
        pv.vt == VT_UI8)
        duration_us = static_cast<s64>(pv.uhVal.QuadPart / 10);
    PropVariantClear(&pv);

    e.reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    for (DWORD i = 0;; i++) {
        IMFMediaType* native = nullptr;
        if (FAILED(e.reader->GetNativeMediaType(i, 0, &native))) break;
        GUID major{}, sub{};
        native->GetGUID(MF_MT_MAJOR_TYPE, &major);
        native->GetGUID(MF_MT_SUBTYPE, &sub);
        Track t;
        t.stream = i;
        auto& kv = t.format.kv;
        kv["mime"] = guid_name(sub);
        kv["durationUs"] = duration_us;
        kv["language"] = std::string("und");
        if (major == MFMediaType_Video) {
            t.video = true;
            read_video_geometry(t, native);
            UINT32 num = 0, den = 0;
            if (SUCCEEDED(MFGetAttributeRatio(native, MF_MT_FRAME_RATE, &num, &den)) && den)
                kv["frame-rate"] = static_cast<s32>((num + den / 2) / den);
            IMFMediaType* out = nullptr;
            MFCreateMediaType(&out);
            out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            HRESULT r = e.reader->SetCurrentMediaType(i, nullptr, out);
            out->Release();
            IMFMediaType* cur = nullptr;
            if (SUCCEEDED(r) && SUCCEEDED(e.reader->GetCurrentMediaType(i, &cur))) {
                read_video_geometry(t, cur);
                cur->Release();
                t.usable = t.width && t.height;
            } else {
                logf("[media] no NV12 decoder for %s (0x%08lx)\n", guid_name(sub).c_str(), r);
            }
            kv["width"] = static_cast<s32>(t.width);
            kv["height"] = static_cast<s32>(t.height);
            kv["rotation-degrees"] = 0;
            kv["max-input-size"] = static_cast<s32>(t.width * t.height * 3 / 2);
        } else if (major == MFMediaType_Audio) {
            IMFMediaType* out = nullptr;
            MFCreateMediaType(&out);
            out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            out->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            out->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            HRESULT r = e.reader->SetCurrentMediaType(i, nullptr, out);
            out->Release();
            IMFMediaType* cur = nullptr;
            IMFMediaType* src = native;
            if (SUCCEEDED(r) && SUCCEEDED(e.reader->GetCurrentMediaType(i, &cur))) {
                src = cur;
                t.usable = true;
            } else {
                logf("[media] no PCM decoder for %s (0x%08lx)\n", guid_name(sub).c_str(), r);
            }
            kv["sample-rate"] = static_cast<s32>(MFGetAttributeUINT32(src, MF_MT_AUDIO_SAMPLES_PER_SECOND, 44100));
            kv["channel-count"] = static_cast<s32>(MFGetAttributeUINT32(src, MF_MT_AUDIO_NUM_CHANNELS, 2));
            kv["max-input-size"] = 512 * 1024;
            if (cur) cur->Release();
        } else {
            native->Release();
            continue;
        }
        native->Release();
        if (!t.usable) continue;  // no Media Foundation decoder: hide the track rather than emit garbage
        ABR_TRACE("media", "[media]   track %zu (stream %lu): %s\n", e.tracks.size(), i, t.format.describe().c_str());
        e.tracks.push_back(std::move(t));
    }
    return !e.tracks.empty();
}

s32 finish_open(Extractor& e, const char* what) {
    std::lock_guard lk(e.m);
    release(e.reader);
    e.tracks.clear();
    e.have = e.eos = false;
    ABR_TRACE("media", "[media] AMediaExtractor_setDataSource(%s): %zu bytes\n", what, e.data.size());
    if (e.data.empty()) return AMEDIA_ERROR_INVALID_PARAMETER;
    if (!open_reader(e)) {
        logf("[media] could not open %s\n", what);
        return AMEDIA_ERROR_MALFORMED;
    }
    return AMEDIA_OK;
}

bool read_fd_range(int fd, s64 off, s64 len, std::vector<u8>& out) {
    if (len <= 0) len = fs::size_fd(fd) - off;
    if (len <= 0 || len > (1ll << 31)) return false;
    out.resize(static_cast<size_t>(len));
    s64 done = 0;
    while (done < len) {
        s64 r = fs::pread_fd(fd, out.data() + done, static_cast<u64>(len - done), off + done);
        if (r <= 0) break;
        done += r;
    }
    out.resize(static_cast<size_t>(done));
    return done > 0;
}

u64 ex_new() { return gaddr(new Extractor()); }
s32 ex_delete(u64 p) {
    delete ex(p);
    return AMEDIA_OK;
}
s32 ex_set_fd(u64 p, int fd, s64 off, s64 len) {
    read_fd_range(fd, off, len, ex(p)->data);
    char what[64];
    std::snprintf(what, sizeof what, "fd %d @%lld+%lld", fd, (long long)off, (long long)len);
    return finish_open(*ex(p), what);
}
s32 ex_set_path(u64 p, u64 loc) {
    std::string path = gstr(loc);
    std::string g = path;
    if (g.rfind("jar:", 0) == 0) g = g.substr(4);
    if (g.rfind("file://", 0) == 0) g = g.substr(7);
    size_t bang = g.find("!/");
    if (bang != std::string::npos) g = g.substr(0, bang) + "/" + g.substr(bang + 2);
    int fd = fs::open_guest(g, 0);
    if (fd >= 0) {
        read_fd_range(fd, 0, -1, ex(p)->data);
        fs::close_fd(fd);
    } else {
        ex(p)->data.clear();
    }
    return finish_open(*ex(p), path.c_str());
}
s32 ex_set_custom(u64 p, u64 src) {
    DataSource* d = ds(src);
    auto& out = ex(p)->data;
    out.clear();
    if (d && d->read_at) {
        s64 size = d->get_size ? static_cast<s64>(cpu::call(d->get_size, {d->user})) : -1;
        constexpr u64 kChunk = 1 << 20;
        u8* tmp = static_cast<u8*>(mem::gmalloc(kChunk));
        for (s64 off = 0; size < 0 || off < size;) {
            u64 want = size < 0 ? kChunk : std::min<u64>(kChunk, static_cast<u64>(size - off));
            s64 r = static_cast<s64>(cpu::call(d->read_at, {d->user, static_cast<u64>(off), gaddr(tmp), want}));
            if (r <= 0) break;
            out.insert(out.end(), tmp, tmp + r);
            off += r;
        }
        mem::gfree(tmp);
    }
    return finish_open(*ex(p), "custom data source");
}
u64 ex_track_count(u64 p) {
    std::lock_guard lk(ex(p)->m);
    return ex(p)->tracks.size();
}
u64 ex_track_format(u64 p, u64 idx) {
    std::lock_guard lk(ex(p)->m);
    if (idx >= ex(p)->tracks.size()) return 0;
    return gaddr(new Format(ex(p)->tracks[idx].format));
}
s32 ex_select(u64 p, u64 idx) {
    Extractor& e = *ex(p);
    std::lock_guard lk(e.m);
    if (idx >= e.tracks.size() || !e.reader) return AMEDIA_ERROR_INVALID_PARAMETER;
    ABR_TRACE("media", "[media] selectTrack %llu\n", (unsigned long long)idx);
    e.tracks[idx].selected = true;
    e.reader->SetStreamSelection(e.tracks[idx].stream, TRUE);
    e.have = e.eos = false;
    return AMEDIA_OK;
}

void copy_video(Track& t, IMFSample* sample, std::vector<u8>& out) {
    IMFMediaBuffer* buf = nullptr;
    if (FAILED(sample->GetBufferByIndex(0, &buf))) return;
    BYTE* base = nullptr;
    LONG pitch = 0;
    IMF2DBuffer* b2 = nullptr;
    DWORD len = 0;
    if (SUCCEEDED(buf->QueryInterface(IID_PPV_ARGS(&b2))) && SUCCEEDED(b2->Lock2D(&base, &pitch))) {
    } else {
        release(b2);
        if (FAILED(buf->Lock(&base, nullptr, &len))) base = nullptr;
        pitch = static_cast<LONG>(t.coded_w);
    }
    if (base && pitch > 0) {
        u32 w = t.width, h = t.height;
        out.resize(static_cast<size_t>(w) * h * 3 / 2);
        const u8* y = base;
        const u8* uv = base + static_cast<size_t>(pitch) * t.coded_h;
        for (u32 r = 0; r < h; r++) std::memcpy(out.data() + static_cast<size_t>(r) * w, y + static_cast<size_t>(r) * pitch, w);
        u8* dst_uv = out.data() + static_cast<size_t>(w) * h;
        for (u32 r = 0; r < h / 2; r++)
            std::memcpy(dst_uv + static_cast<size_t>(r) * w, uv + static_cast<size_t>(r) * pitch, w);
    }
    if (b2) {
        b2->Unlock2D();
        b2->Release();
    } else if (base) {
        buf->Unlock();
    }
    buf->Release();
}

void copy_audio(IMFSample* sample, std::vector<u8>& out) {
    IMFMediaBuffer* buf = nullptr;
    if (FAILED(sample->ConvertToContiguousBuffer(&buf))) return;
    BYTE* p = nullptr;
    DWORD len = 0;
    if (SUCCEEDED(buf->Lock(&p, nullptr, &len))) {
        out.assign(p, p + len);
        buf->Unlock();
    }
    buf->Release();
}

// Make the next decoded sample current (caller holds e.m).
void fetch(Extractor& e) {
    while (!e.have && !e.eos && e.reader) {
        DWORD stream = 0, flags = 0;
        LONGLONG ts = 0;
        IMFSample* sample = nullptr;
        HRESULT hr = e.reader->ReadSample(MF_SOURCE_READER_ANY_STREAM, 0, &stream, &flags, &ts, &sample);
        if (FAILED(hr)) {
            logf("[media] ReadSample failed: 0x%08lx\n", hr);
            e.eos = true;
            break;
        }
        int ti = -1;
        for (size_t i = 0; i < e.tracks.size(); i++)
            if (e.tracks[i].stream == stream) ti = static_cast<int>(i);
        if (ti >= 0 && (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) && e.tracks[ti].video) {
            IMFMediaType* cur = nullptr;
            if (SUCCEEDED(e.reader->GetCurrentMediaType(stream, &cur))) {
                Track& t = e.tracks[ti];
                u32 ow = t.width, oh = t.height;
                read_video_geometry(t, cur);
                t.width = ow, t.height = oh;  // keep the advertised size; only the coded layout may change
                cur->Release();
            }
        }
        if (ti >= 0 && (flags & MF_SOURCE_READERF_ENDOFSTREAM)) e.tracks[ti].ended = true;
        if (sample && ti >= 0) {
            Track& t = e.tracks[ti];
            e.cur.clear();
            if (t.video) copy_video(t, sample, e.cur);
            else copy_audio(sample, e.cur);
            e.cur_track = ti;
            e.cur_time = ts / 10;
            e.have = !e.cur.empty();
            static std::atomic<u64> n_samples{0};
            u64 n = n_samples++;
            if (n < 4 || n % 300 == 0)
                ABR_TRACE("media", "[media] sample #%llu track %d t=%lldus %zu bytes\n", (unsigned long long)n, ti,
                          (long long)e.cur_time, e.cur.size());
        }
        release(sample);
        bool all_ended = true;
        for (auto& t : e.tracks)
            if (t.selected && !t.ended) all_ended = false;
        if (!e.have && all_ended) e.eos = true;
        if (flags & MF_SOURCE_READERF_ERROR) e.eos = true;
    }
}

s64 ex_read_sample(u64 p, u64 buffer, u64 capacity) {
    Extractor& e = *ex(p);
    std::lock_guard lk(e.m);
    fetch(e);
    if (!e.have) return -1;
    if (e.cur.size() > capacity) {
        static bool warned = false;
        if (!warned) logf("[media] readSampleData: sample of %zu bytes exceeds buffer of %llu\n", e.cur.size(),
                          (unsigned long long)capacity);
        warned = true;
        return -1;
    }
    std::memcpy(gptr<void>(buffer), e.cur.data(), e.cur.size());
    return static_cast<s64>(e.cur.size());
}
s32 ex_sample_track(u64 p) {
    Extractor& e = *ex(p);
    std::lock_guard lk(e.m);
    fetch(e);
    return e.have ? e.cur_track : -1;
}
s64 ex_sample_time(u64 p) {
    Extractor& e = *ex(p);
    std::lock_guard lk(e.m);
    fetch(e);
    return e.have ? e.cur_time : -1;
}
bool ex_advance(u64 p) {
    Extractor& e = *ex(p);
    std::lock_guard lk(e.m);
    fetch(e);
    if (!e.have) return false;
    e.have = false;
    fetch(e);
    return e.have;
}
s32 ex_seek(u64 p, s64 time_us, s32 mode) {
    Extractor& e = *ex(p);
    std::lock_guard lk(e.m);
    ABR_TRACE("media", "[media] seekTo %lld (mode %d)\n", (long long)time_us, mode);
    if (!e.reader) return AMEDIA_ERROR_INVALID_PARAMETER;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_I8;
    pv.hVal.QuadPart = std::max<s64>(0, time_us) * 10;
    HRESULT hr = e.reader->SetCurrentPosition(GUID_NULL, pv);
    e.have = e.eos = false;
    for (auto& t : e.tracks) t.ended = false;
    return SUCCEEDED(hr) ? AMEDIA_OK : AMEDIA_ERROR_UNKNOWN;
}

// ---- AMediaCodec (pass-through) -----------------------------------------------------------------
struct Codec {
    enum State { Free, Input, Queued, Output };
    struct Buf {
        u8* mem = nullptr;
        u64 cap = 0;
        State state = Free;
        s32 offset = 0, size = 0;
        s64 pts = 0;
        u32 flags = 0;
    };
    std::mutex m;
    std::condition_variable cv;
    std::string mime;
    Format out_fmt;
    std::vector<Buf> bufs;
    std::deque<int> outq;
    bool format_reported = false;
    ~Codec() {
        for (auto& b : bufs) mem::gfree(b.mem);
    }
};
Codec* codec(u64 p) { return gptr<Codec>(p); }

u64 c_create(u64 mime) {
    Codec* c = new Codec();
    c->mime = mime ? gstr(mime) : "";
    ABR_TRACE("media", "[media] AMediaCodec_createDecoderByType(%s)\n", c->mime.c_str());
    return gaddr(c);
}
s32 c_delete(u64 p) {
    delete codec(p);
    return AMEDIA_OK;
}
s32 c_configure(u64 p, u64 format, u64 surface, u64, u32 flags) {
    Codec& c = *codec(p);
    std::lock_guard lk(c.m);
    s32 w = 0, h = 0, rate = 44100, ch = 2, max_in = 0;
    f_get_i32(format, gaddr("width"), gaddr(&w));
    f_get_i32(format, gaddr("height"), gaddr(&h));
    f_get_i32(format, gaddr("sample-rate"), gaddr(&rate));
    f_get_i32(format, gaddr("channel-count"), gaddr(&ch));
    f_get_i32(format, gaddr("max-input-size"), gaddr(&max_in));
    ABR_TRACE("media", "[media] AMediaCodec_configure(%s, %s, surface=%llx, flags=%u)\n", c.mime.c_str(),
              format ? fmt(format)->describe().c_str() : "null", (unsigned long long)surface, flags);
    if (surface) logf("[media] decoding to a surface is not supported; using buffer output\n");
    bool video = c.mime.rfind("video/", 0) == 0;
    auto& kv = c.out_fmt.kv;
    kv.clear();
    u64 cap;
    if (video) {
        kv["mime"] = std::string("video/raw");
        kv["width"] = w;
        kv["height"] = h;
        kv["stride"] = w;
        kv["slice-height"] = h;
        kv["color-format"] = COLOR_FormatYUV420SemiPlanar;
        kv["crop-left"] = 0;
        kv["crop-top"] = 0;
        kv["crop-right"] = w - 1;
        kv["crop-bottom"] = h - 1;
        cap = static_cast<u64>(w) * h * 3 / 2;
    } else {
        kv["mime"] = std::string("audio/raw");
        kv["sample-rate"] = rate;
        kv["channel-count"] = ch;
        kv["pcm-encoding"] = 2;
        cap = 512 * 1024;
    }
    cap = std::max<u64>({cap, static_cast<u64>(std::max(max_in, 0)), 64 * 1024});
    for (auto& b : c.bufs) mem::gfree(b.mem);
    c.bufs.assign(video ? 4 : 8, {});
    for (auto& b : c.bufs) {
        b.mem = static_cast<u8*>(mem::gmalloc(cap));
        b.cap = cap;
    }
    c.outq.clear();
    c.format_reported = false;
    return AMEDIA_OK;
}
s32 c_ok() { return AMEDIA_OK; }
s32 c_flush(u64 p) {
    Codec& c = *codec(p);
    std::lock_guard lk(c.m);
    for (auto& b : c.bufs) b.state = Codec::Free;
    c.outq.clear();
    c.cv.notify_all();
    return AMEDIA_OK;
}
template <class Pred>
bool wait_for(Codec& c, std::unique_lock<std::mutex>& lk, s64 timeout_us, Pred pred) {
    if (timeout_us < 0) {
        c.cv.wait(lk, pred);
        return true;
    }
    return c.cv.wait_for(lk, std::chrono::microseconds(timeout_us), pred);
}
s64 c_dequeue_input(u64 p, s64 timeout_us) {
    Codec& c = *codec(p);
    std::unique_lock lk(c.m);
    auto free_idx = [&] {
        for (size_t i = 0; i < c.bufs.size(); i++)
            if (c.bufs[i].state == Codec::Free) return static_cast<int>(i);
        return -1;
    };
    if (!wait_for(c, lk, timeout_us, [&] { return free_idx() >= 0; })) return INFO_TRY_AGAIN_LATER;
    int i = free_idx();
    c.bufs[i].state = Codec::Input;
    return i;
}
u64 c_input_buffer(u64 p, u64 idx, u64 out_size) {
    Codec& c = *codec(p);
    std::lock_guard lk(c.m);
    if (idx >= c.bufs.size()) return 0;
    if (out_size) *gptr<u64>(out_size) = c.bufs[idx].cap;
    return gaddr(c.bufs[idx].mem);
}
s32 c_queue_input(u64 p, u64 idx, s64 offset, u64 size, u64 pts, u32 flags) {
    Codec& c = *codec(p);
    std::lock_guard lk(c.m);
    if (idx >= c.bufs.size() || c.bufs[idx].state != Codec::Input) return AMEDIA_ERROR_INVALID_PARAMETER;
    auto& b = c.bufs[idx];
    if (flags & BUFFER_FLAG_CODEC_CONFIG) {
        b.state = Codec::Free;
    } else {
        b.state = Codec::Queued;
        b.offset = static_cast<s32>(offset);
        b.size = static_cast<s32>(size);
        b.pts = static_cast<s64>(pts);
        b.flags = flags;
        c.outq.push_back(static_cast<int>(idx));
    }
    c.cv.notify_all();
    return AMEDIA_OK;
}
s64 c_dequeue_output(u64 p, u64 info, s64 timeout_us) {
    Codec& c = *codec(p);
    std::unique_lock lk(c.m);
    if (!wait_for(c, lk, timeout_us, [&] { return !c.outq.empty(); })) return INFO_TRY_AGAIN_LATER;
    if (!c.format_reported) {
        c.format_reported = true;
        return INFO_OUTPUT_FORMAT_CHANGED;
    }
    int i = c.outq.front();
    c.outq.pop_front();
    auto& b = c.bufs[i];
    b.state = Codec::Output;
    if (info) {
        *gptr<s32>(info) = b.offset;
        *gptr<s32>(info + 4) = b.size;
        *gptr<s64>(info + 8) = b.pts;
        *gptr<u32>(info + 16) = b.flags;
    }
    return i;
}
u64 c_output_buffer(u64 p, u64 idx, u64 out_size) {
    Codec& c = *codec(p);
    std::lock_guard lk(c.m);
    if (idx >= c.bufs.size()) return 0;
    if (out_size) *gptr<u64>(out_size) = c.bufs[idx].cap;
    return gaddr(c.bufs[idx].mem);
}
s32 c_release_output(u64 p, u64 idx, bool) {
    Codec& c = *codec(p);
    std::lock_guard lk(c.m);
    if (idx >= c.bufs.size() || c.bufs[idx].state != Codec::Output) return AMEDIA_ERROR_INVALID_PARAMETER;
    c.bufs[idx].state = Codec::Free;
    c.cv.notify_all();
    return AMEDIA_OK;
}
u64 c_output_format(u64 p) {
    Codec& c = *codec(p);
    std::lock_guard lk(c.m);
    return gaddr(new Format(c.out_fmt));
}
s32 c_set_surface(u64, u64) { return AMEDIA_ERROR_UNSUPPORTED; }

}  // namespace

void register_media() {
    static const char* keys[][2] = {
        {"AMEDIAFORMAT_KEY_CHANNEL_COUNT", "channel-count"}, {"AMEDIAFORMAT_KEY_COLOR_FORMAT", "color-format"},
        {"AMEDIAFORMAT_KEY_COLOR_RANGE", "color-range"}, {"AMEDIAFORMAT_KEY_COLOR_STANDARD", "color-standard"},
        {"AMEDIAFORMAT_KEY_DURATION", "durationUs"}, {"AMEDIAFORMAT_KEY_ENCODER_DELAY", "encoder-delay"},
        {"AMEDIAFORMAT_KEY_FRAME_RATE", "frame-rate"}, {"AMEDIAFORMAT_KEY_HEIGHT", "height"},
        {"AMEDIAFORMAT_KEY_LANGUAGE", "language"}, {"AMEDIAFORMAT_KEY_MIME", "mime"},
        {"AMEDIAFORMAT_KEY_ROTATION", "rotation-degrees"}, {"AMEDIAFORMAT_KEY_SAMPLE_RATE", "sample-rate"},
        {"AMEDIAFORMAT_KEY_SLICE_HEIGHT", "slice-height"}, {"AMEDIAFORMAT_KEY_STRIDE", "stride"},
        {"AMEDIAFORMAT_KEY_WIDTH", "width"},
    };
    for (auto& k : keys) {
        u64* var = static_cast<u64*>(mem::gmalloc(8));
        *var = gaddr(mem::gstrdup(k[1]));
        imports::add_data(k[0], gaddr(var));
    }
    ABR_REG("AMediaFormat_new", f_new);
    ABR_REG("AMediaFormat_delete", f_delete);
    ABR_REG("AMediaFormat_getInt32", f_get_i32);
    ABR_REG("AMediaFormat_getInt64", f_get_i64);
    ABR_REG("AMediaFormat_getFloat", f_get_float);
    ABR_REG("AMediaFormat_getString", f_get_string);
    ABR_REG("AMediaFormat_setInt32", f_set_i32);

    ABR_REG("AMediaDataSource_new", ds_new);
    ABR_REG("AMediaDataSource_delete", ds_delete);
    ABR_REG("AMediaDataSource_setUserdata", ds_set_user);
    ABR_REG("AMediaDataSource_setReadAt", ds_set_read_at);
    ABR_REG("AMediaDataSource_setGetSize", ds_set_get_size);
    ABR_REG("AMediaDataSource_setClose", ds_set_close);

    ABR_REG("AMediaExtractor_new", ex_new);
    ABR_REG("AMediaExtractor_delete", ex_delete);
    ABR_REG("AMediaExtractor_setDataSource", ex_set_path);
    ABR_REG("AMediaExtractor_setDataSourceFd", ex_set_fd);
    ABR_REG("AMediaExtractor_setDataSourceCustom", ex_set_custom);
    ABR_REG("AMediaExtractor_getTrackCount", ex_track_count);
    ABR_REG("AMediaExtractor_getTrackFormat", ex_track_format);
    ABR_REG("AMediaExtractor_selectTrack", ex_select);
    ABR_REG("AMediaExtractor_readSampleData", ex_read_sample);
    ABR_REG("AMediaExtractor_getSampleTrackIndex", ex_sample_track);
    ABR_REG("AMediaExtractor_getSampleTime", ex_sample_time);
    ABR_REG("AMediaExtractor_advance", ex_advance);
    ABR_REG("AMediaExtractor_seekTo", ex_seek);

    ABR_REG("AMediaCodec_createDecoderByType", c_create);
    ABR_REG("AMediaCodec_delete", c_delete);
    ABR_REG("AMediaCodec_configure", c_configure);
    ABR_REG("AMediaCodec_start", c_ok);
    ABR_REG("AMediaCodec_stop", c_ok);
    ABR_REG("AMediaCodec_flush", c_flush);
    ABR_REG("AMediaCodec_dequeueInputBuffer", c_dequeue_input);
    ABR_REG("AMediaCodec_getInputBuffer", c_input_buffer);
    ABR_REG("AMediaCodec_queueInputBuffer", c_queue_input);
    ABR_REG("AMediaCodec_dequeueOutputBuffer", c_dequeue_output);
    ABR_REG("AMediaCodec_getOutputBuffer", c_output_buffer);
    ABR_REG("AMediaCodec_releaseOutputBuffer", c_release_output);
    ABR_REG("AMediaCodec_getOutputFormat", c_output_format);
    ABR_REG("AMediaCodec_setOutputSurface", c_set_surface);
}

}  // namespace abr
