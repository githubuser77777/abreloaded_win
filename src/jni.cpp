// Fake JNI: a small Java object model answering the calls Unity makes.
#include "jni.h"

#include "android.h"
#include "bionic.h"
#include "memory.h"

#include <windows.h>

#include <algorithm>
#include <bit>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>

namespace abr {

namespace fs {
int open_guest(const std::string& gpath, int flags);
int close_fd(int fd);
s64 read_fd(int fd, void* buf, u64 len);
s64 lseek_fd(int fd, s64 off, int whence);
s64 size_fd(int fd);
}  // namespace fs
s64 clock_now_ns(int clock);
std::wstring widen(const std::string& s);
std::string narrow_w(const std::wstring& w);

namespace jni {

namespace {

// =============================================================================
// Object model
constexpr u32 kMagic = 0x4a4f424a;

struct JVal {
    u64 i = 0;
    double d = 0;
};

struct JObj {
    u32 magic = kMagic;
    enum Kind { Obj, Str, Class, PArr, OArr } kind = Obj;
    std::string cls;               // Java class name with '/' separators
    std::string s;                 // String contents (UTF-8) / Class name
    std::u16string s16;            // lazily built UTF-16 copy
    char elem = 0;                 // primitive array element type
    std::vector<u8> data;          // primitive array storage
    std::vector<u64> objs;         // object array storage
    std::map<std::string, JVal> fields;
    // Specialised payloads.
    int fd = -1;
    s64 off = 0, len = 0;
    std::string path;              // java.io.File
    std::string prefs;             // SharedPreferences name
    std::vector<std::pair<std::string, JVal>> entries;  // map / iterator snapshot
    size_t cursor = 0;
    char box = 0;                  // boxed primitive type
    JVal boxed;
};

std::mutex g_mutex;
std::unordered_map<std::string, JObj*> g_classes;

JObj* obj(u64 h) {
    JObj* o = gptr<JObj>(h);
    if (!o) return nullptr;
    if (o->magic != kMagic) {
        logf("[jni] warning: non-JNI handle %llx used as jobject\n", (unsigned long long)h);
        return nullptr;
    }
    return o;
}

u64 make(JObj* o) { return gaddr(o); }

u64 new_obj(const std::string& cls) {
    auto* o = new JObj();
    o->cls = cls;
    return make(o);
}

u64 new_str(const std::string& s) {
    auto* o = new JObj();
    o->kind = JObj::Str;
    o->cls = "java/lang/String";
    o->s = s;
    return make(o);
}

u64 find_class(const std::string& name) {
    std::lock_guard lk(g_mutex);
    auto& c = g_classes[name];
    if (!c) {
        c = new JObj();
        c->kind = JObj::Class;
        c->cls = "java/lang/Class";
        c->s = name;
    }
    return make(c);
}

u64 new_parray(char elem, size_t n) {
    static const std::map<char, int> sizes = {{'Z', 1}, {'B', 1}, {'C', 2}, {'S', 2}, {'I', 4}, {'J', 8}, {'F', 4}, {'D', 8}};
    auto* o = new JObj();
    o->kind = JObj::PArr;
    o->cls = std::string("[") + elem;
    o->elem = elem;
    o->data.assign(n * sizes.at(elem) + 8, 0);  // +8 so data() is never null
    o->len = static_cast<s64>(n);
    return make(o);
}

u64 new_oarray(const std::string& elem_cls, size_t n) {
    auto* o = new JObj();
    o->kind = JObj::OArr;
    o->cls = "[L" + elem_cls + ";";
    o->objs.assign(n, 0);
    o->len = static_cast<s64>(n);
    return make(o);
}

u64 box(char t, JVal v) {
    static const std::map<char, const char*> names = {{'I', "java/lang/Integer"}, {'J', "java/lang/Long"},
                                                      {'F', "java/lang/Float"},   {'D', "java/lang/Double"},
                                                      {'Z', "java/lang/Boolean"}};
    auto* o = new JObj();
    o->cls = names.count(t) ? names.at(t) : "java/lang/Object";
    o->box = t;
    o->boxed = v;
    return make(o);
}

std::string str_of(u64 h) {
    JObj* o = obj(h);
    return o && o->kind == JObj::Str ? o->s : std::string();
}

bool has(const std::string& s, const char* needle) { return s.find(needle) != std::string::npos; }

// ---- signatures ---------------------------------------------------------------------
struct Sig {
    std::vector<char> args;  // 'L' for objects/arrays
    char ret = 'V';
    std::string ret_cls;     // for 'L'/'['
};
Sig parse_sig(const std::string& sig) {
    Sig s;
    size_t i = 1;
    auto skip_type = [&](size_t& p) -> std::string {
        size_t start = p;
        while (sig[p] == '[') p++;
        if (sig[p] == 'L') p = sig.find(';', p);
        p++;
        return sig.substr(start, p - start);
    };
    while (i < sig.size() && sig[i] != ')') {
        char c = sig[i];
        skip_type(i);
        s.args.push_back(c == '[' ? 'L' : c);
    }
    i++;
    if (i < sig.size()) {
        s.ret = sig[i] == '[' ? '[' : sig[i];
        std::string t = skip_type(i);
        if (s.ret == 'L') s.ret_cls = t.substr(1, t.size() - 2);
        else if (s.ret == '[') s.ret_cls = t;
    }
    return s;
}

struct MethodId {
    std::string cls, name, sig;
    bool is_static;
    Sig parsed;
};
struct FieldId {
    std::string cls, name, sig;
    bool is_static;
};

std::map<std::string, MethodId*> g_methods;
std::map<std::string, FieldId*> g_fields;
std::map<std::string, JVal> g_static_fields;
std::map<std::string, u64> g_natives;

// ---- environment objects --------------------------------------------------------------
u64 g_vm = 0, g_env = 0;
u64 g_context = 0, g_player = 0, g_surface = 0, g_assets = 0;

std::string asset_host_path(const std::string& name) {
    std::string n = name;
    while (!n.empty() && n[0] == '/') n.erase(0, 1);
    std::replace(n.begin(), n.end(), '/', '\\');
    return paths::game_dir() + "\\assets\\" + n;
}
std::string asset_guest_path(const std::string& name) {
    std::string n = name;
    while (!n.empty() && n[0] == '/') n.erase(0, 1);
    return paths::apk_path() + "/assets/" + n;
}

u64 file_obj(const std::string& guest_path) {
    u64 h = new_obj("java/io/File");
    obj(h)->path = guest_path;
    return h;
}

// ---- SharedPreferences -------------------------------------------------------------------
struct Prefs {
    std::map<std::string, std::pair<char, std::string>> kv;
    bool loaded = false;
};
std::map<std::string, Prefs> g_prefs;

std::string prefs_file(const std::string& name) { return paths::data_dir() + "\\internal\\shared_prefs\\" + name + ".txt"; }
std::string esc(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        if (c == '%' || c == '\t' || c == '\n' || c == '\r') {
            char b[4];
            std::snprintf(b, sizeof b, "%%%02X", c);
            o += b;
        } else {
            o.push_back(static_cast<char>(c));
        }
    }
    return o;
}
std::string unesc(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) {
            o.push_back(static_cast<char>(std::strtol(s.substr(i + 1, 2).c_str(), nullptr, 16)));
            i += 2;
        } else {
            o.push_back(s[i]);
        }
    }
    return o;
}
Prefs& prefs(const std::string& name) {
    Prefs& p = g_prefs[name];
    if (!p.loaded) {
        p.loaded = true;
        FILE* f = _wfopen(widen(prefs_file(name)).c_str(), L"rb");
        if (f) {
            char line[65536];
            while (std::fgets(line, sizeof line, f)) {
                std::string l = line;
                while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
                size_t a = l.find('\t'), b = l.find('\t', a + 1);
                if (a != 1 || b == std::string::npos) continue;
                std::string key = unesc(l.substr(2, b - 2));
                if (key.empty()) continue;  // written by older builds whose Uri.encode returned ""
                p.kv[key] = {l[0], unesc(l.substr(b + 1))};
            }
            std::fclose(f);
        }
    }
    return p;
}
void save_prefs(const std::string& name) {
    Prefs& p = prefs(name);
    std::string tmp = prefs_file(name) + ".tmp";
    FILE* f = _wfopen(widen(tmp).c_str(), L"wb");
    if (!f) return;
    for (auto& [k, v] : p.kv) std::fprintf(f, "%c\t%s\t%s\n", v.first, esc(k).c_str(), esc(v.second).c_str());
    std::fclose(f);
    MoveFileExW(widen(tmp).c_str(), widen(prefs_file(name)).c_str(), MOVEFILE_REPLACE_EXISTING);
}
u64 prefs_value_obj(const std::pair<char, std::string>& v) {
    JVal j;
    switch (v.first) {
    case 'I': j.i = static_cast<u64>(std::strtoll(v.second.c_str(), nullptr, 10)); return box('I', j);
    case 'J': j.i = static_cast<u64>(std::strtoll(v.second.c_str(), nullptr, 10)); return box('J', j);
    case 'F': j.d = std::strtod(v.second.c_str(), nullptr); return box('F', j);
    case 'Z': j.i = v.second == "1"; return box('Z', j);
    default: return new_str(v.second);
    }
}

// ---- input events --------------------------------------------------------------------------
struct Motion {
    int action, index;
    std::vector<Pointer> ptrs;
    s64 time_ns;
};
std::map<u64, Motion> g_motion;  // keyed by event object
std::mutex g_motion_mutex;
u64 g_motion_ring[64];           // reusable event objects handed to nativeInjectEvent

// =============================================================================
// Method dispatch
std::set<std::string> g_logged;
void note_unhandled(const MethodId* m, const char* what) {
    std::string key = m->cls + "." + m->name + m->sig;
    std::lock_guard lk(g_mutex);
    if (g_logged.insert(key).second) logf("[jni] default %s for %s%s.%s%s\n", what, m->is_static ? "static " : "", m->cls.c_str(), m->name.c_str(), m->sig.c_str());
}

JVal ret_obj(u64 h) {
    JVal v;
    v.i = h;
    return v;
}
JVal ret_int(s64 x) {
    JVal v;
    v.i = static_cast<u64>(x);
    return v;
}
JVal ret_f(double d) {
    JVal v;
    v.d = d;
    return v;
}

JVal default_return(const MethodId* m) {
    switch (m->parsed.ret) {
    case 'V': return {};
    case 'L':
        if (m->parsed.ret_cls == "java/lang/String") {
            note_unhandled(m, "\"\"");
            return ret_obj(new_str(""));
        }
        note_unhandled(m, "object");
        return ret_obj(new_obj(m->parsed.ret_cls));
    case '[': {
        note_unhandled(m, "empty array");
        const std::string& t = m->parsed.ret_cls;
        if (t.size() == 2) return ret_obj(new_parray(t[1], 0));
        return ret_obj(new_oarray(t.substr(2, t.size() - 3), 0));
    }
    default: note_unhandled(m, "0"); return {};
    }
}

u64 string_array(const std::vector<std::string>& items) {
    u64 a = new_oarray("java/lang/String", items.size());
    for (size_t i = 0; i < items.size(); i++) obj(a)->objs[i] = new_str(items[i]);
    return a;
}

// ---- Java loopers: the UI thread and HandlerThreads run queued Runnables/Messages ----
MethodId* method_id(u64 clazz, const char* name, const char* sig, bool is_static);
struct LooperTask {
    s64 due_ns;
    u64 seq;
    std::function<void()> fn;
};
struct JLooper {
    std::string name;
    std::mutex m;
    std::condition_variable cv;
    std::vector<LooperTask> tasks;
    u64 next_seq = 0;
    std::thread th;
};
JLooper* g_ui_looper = nullptr;
u64 g_ui_looper_obj = 0;
thread_local JLooper* tl_looper = nullptr;

void looper_loop(JLooper* l) {
    cpu::GuestThread* t = cpu::self();
    std::snprintf(t->name, sizeof t->name, "%s", l->name.c_str());
    tl_looper = l;
    for (;;) {
        std::function<void()> fn;
        {
            std::unique_lock lk(l->m);
            for (;;) {
                if (!l->tasks.empty()) {
                    auto it = std::min_element(l->tasks.begin(), l->tasks.end(), [](auto& a, auto& b) {
                        return a.due_ns != b.due_ns ? a.due_ns < b.due_ns : a.seq < b.seq;
                    });
                    s64 now = clock_now_ns(1);
                    if (it->due_ns <= now) {
                        fn = std::move(it->fn);
                        l->tasks.erase(it);
                        break;
                    }
                    l->cv.wait_for(lk, std::chrono::nanoseconds(std::min<s64>(it->due_ns - now, 50000000)));
                } else {
                    l->cv.wait_for(lk, std::chrono::milliseconds(50));
                }
            }
        }
        fn();
    }
}

JLooper* new_looper(const std::string& name) {
    auto* l = new JLooper();
    l->name = name;
    l->th = std::thread(looper_loop, l);
    l->th.detach();
    return l;
}

u64 looper_obj(JLooper* l) {
    u64 h = new_obj("android/os/Looper");
    obj(h)->fields["looper"].i = gaddr(l);
    return h;
}

JLooper* looper_of(u64 h) {
    JObj* o = obj(h);
    if (!o) return g_ui_looper;
    auto it = o->fields.find("looper");
    return it != o->fields.end() && it->second.i ? gptr<JLooper>(it->second.i) : g_ui_looper;
}

void post(JLooper* l, s64 delay_ms, std::function<void()> fn) {
    if (!l) l = g_ui_looper;
    std::lock_guard lk(l->m);
    l->tasks.push_back({clock_now_ns(1) + std::max<s64>(delay_ms, 0) * 1000000, l->next_seq++, std::move(fn)});
    l->cv.notify_all();
}

// ---- interface proxies (bitter.jnibridge.JNIBridge) -------------------------------
bool is_proxy(JObj* o) { return o && o->fields.count("proxy_ptr"); }

u64 method_obj(const std::string& cls, const std::string& name, const std::string& sig) {
    u64 m = new_obj("java/lang/reflect/Method");
    JObj* x = obj(m);
    x->s = name;
    x->path = sig;
    x->prefs = cls;
    // FromReflectedMethod must yield the same jmethodID GetMethodID returns.
    x->fields["mid"].i = gaddr(method_id(find_class(cls), name.c_str(), sig.c_str(), false));
    return m;
}

// Call the guest's AndroidJavaProxy implementation for proxy.name(sig)(args).
u64 invoke_proxy(JObj* proxy, const std::string& iface, const std::string& name, const std::string& sig,
                 const std::vector<u64>& args) {
    u64 fn;
    {
        std::lock_guard lk(g_mutex);
        auto it = g_natives.find("bitter/jnibridge/JNIBridge.invoke");
        fn = it == g_natives.end() ? 0 : it->second;
    }
    if (!fn) {
        logf("[jni] proxy %s.%s called but JNIBridge.invoke is not registered\n", iface.c_str(), name.c_str());
        return 0;
    }
    u64 arr = new_oarray("java/lang/Object", args.size());
    for (size_t i = 0; i < args.size(); i++) obj(arr)->objs[i] = args[i];
    ABR_TRACE("jni", "[jni] proxy invoke %s.%s%s\n", iface.c_str(), name.c_str(), sig.c_str());
    return cpu::call(fn, {g_env, find_class("bitter/jnibridge/JNIBridge"), proxy->fields["proxy_ptr"].i,
                          find_class(iface), method_obj(iface, name, sig), arr});
}

std::string proxy_iface(JObj* p, const char* hint) {
    for (u64 c : p->objs) {
        JObj* k = obj(c);
        if (k && has(k->s, hint)) return k->s;
    }
    JObj* k = p->objs.empty() ? nullptr : obj(p->objs[0]);
    return k ? k->s : "java/lang/Object";
}

// Run a java.lang.Runnable we were handed.
void run_runnable(u64 r) {
    JObj* o = obj(r);
    if (is_proxy(o)) invoke_proxy(o, proxy_iface(o, "Runnable"), "run", "()V", {});
    else ABR_TRACE("jni", "[jni] cannot run non-proxy Runnable of class %s\n", o ? o->cls.c_str() : "null");
}

// Deliver an android.os.Message to its Handler's callback.
void dispatch_message(u64 handler, u64 msg) {
    JObj* h = obj(handler);
    if (!h) return;
    u64 cb = h->fields["callback"].i;
    if (JObj* m = obj(msg); m && m->fields.count("callback") && m->fields["callback"].i) {
        run_runnable(m->fields["callback"].i);
        return;
    }
    JObj* c = obj(cb);
    if (is_proxy(c)) invoke_proxy(c, proxy_iface(c, "Callback"), "handleMessage", "(Landroid/os/Message;)Z", {msg});
    else ABR_TRACE("jni", "[jni] message for handler without a proxy callback dropped\n");
}

u64 new_message(u64 handler, s64 what) {
    u64 m = new_obj("android/os/Message");
    JObj* x = obj(m);
    x->fields["what"].i = static_cast<u64>(what);
    x->fields["target"].i = handler;
    return m;
}

// Read up to n bytes from an fd-backed stream object.
s64 stream_read(JObj* s, void* buf, s64 n) {
    if (s->fd < 0) return -1;
    s64 left = s->len - s->off;
    if (left <= 0) return -1;
    n = std::min(n, left);
    fs::lseek_fd(s->fd, s->off, 0);
    s64 got = fs::read_fd(s->fd, buf, static_cast<u64>(n));
    if (got <= 0) return -1;
    s->off += got;
    return got;
}

struct MethodId;
struct FieldId;
MethodId* method_id(u64 clazz, const char* name, const char* sig, bool is_static);
FieldId* field_id(u64 clazz, const char* name, const char* sig, bool is_static);

JVal call(u64 self, const MethodId* m, std::vector<JVal>& a) {
    const std::string& name = m->name;
    JObj* o = obj(self);
    const std::string rcls = o ? (o->kind == JObj::Class ? o->s : o->cls) : m->cls;
    const std::string& cls = m->cls;
    auto arg_str = [&](size_t i) { return i < a.size() ? str_of(a[i].i) : std::string(); };
    auto is = [&](const char* c) { return has(cls, c) || has(rcls, c); };
    ABR_TRACE("jni", "[jni] call %s.%s%s (recv %s)\n", cls.c_str(), name.c_str(), m->sig.c_str(), rcls.c_str());

    // ---- Unity's ReflectionHelper: resolves IDs for managed AndroidJNI calls --------
    if (is("ReflectionHelper") && (name == "getMethodID" || name == "getConstructorID" || name == "getFieldID")) {
        u64 klass = a.size() > 0 ? a[0].i : 0;
        if (name == "getConstructorID") {
            u64 r = new_obj("java/lang/reflect/Constructor");
            obj(r)->fields["mid"].i = gaddr(method_id(klass, "<init>", arg_str(1).c_str(), false));
            return ret_obj(r);
        }
        bool is_static = a.size() > 3 && a[3].i != 0;
        std::string n = arg_str(1), s = arg_str(2);
        ABR_TRACE("jni", "[jni] ReflectionHelper.%s(%s, %s, static=%d)\n", name.c_str(), n.c_str(), s.c_str(), is_static);
        if (name == "getFieldID") {
            u64 r = new_obj("java/lang/reflect/Field");
            obj(r)->fields["fid"].i = gaddr(field_id(klass, n.c_str(), s.c_str(), is_static));
            return ret_obj(r);
        }
        u64 r = new_obj("java/lang/reflect/Method");
        obj(r)->fields["mid"].i = gaddr(method_id(klass, n.c_str(), s.c_str(), is_static));
        return ret_obj(r);
    }

    // ---- JNIBridge proxies, reflection, loopers -------------------------------------------
    if (is("bitter/jnibridge/JNIBridge")) {
        if (name == "newInterfaceProxy") {
            u64 p = new_obj("bitter/jnibridge/Proxy");
            obj(p)->fields["proxy_ptr"].i = a[0].i;
            if (JObj* arr = obj(a[1].i)) obj(p)->objs = arr->objs;
            ABR_TRACE("jni", "[jni] new proxy for %s\n", proxy_iface(obj(p), "").c_str());
            return ret_obj(p);
        }
        if (name == "disableInterfaceProxy") {
            if (JObj* p = obj(a[0].i)) p->fields.erase("proxy_ptr");
            return {};
        }
    }
    if (is_proxy(o) && name != "hashCode" && name != "equals" && name != "toString") {
        std::vector<u64> args;
        for (size_t i = 0; i < a.size() && i < m->parsed.args.size(); i++) {
            char t = m->parsed.args[i];
            args.push_back(t == 'L' ? a[i].i : box(t == 'B' || t == 'S' || t == 'C' ? 'I' : t, a[i]));
        }
        u64 r = invoke_proxy(o, cls, name, m->sig, args);
        JObj* ro = obj(r);
        if (m->parsed.ret == 'L' || m->parsed.ret == '[') return ret_obj(r);
        if (m->parsed.ret == 'V' || !ro) return {};
        if (m->parsed.ret == 'F' || m->parsed.ret == 'D') return ret_f(ro->box == 'F' || ro->box == 'D' ? ro->boxed.d : 0);
        return ret_int(static_cast<s64>(ro->boxed.i));
    }
    if (o && o->cls == "java/lang/reflect/Method") {
        if (name == "getName") return ret_obj(new_str(o->s));
        if (name == "getDeclaringClass") return ret_obj(find_class(o->prefs));
        if (name == "toString" || name == "toGenericString") return ret_obj(new_str(o->prefs + "." + o->s + o->path));
        if (name == "getParameterTypes") {
            Sig s = parse_sig(o->path);
            u64 arr = new_oarray("java/lang/Class", s.args.size());
            for (size_t i = 0; i < s.args.size(); i++) obj(arr)->objs[i] = find_class(std::string(1, s.args[i]));
            return ret_obj(arr);
        }
        if (name == "getParameterCount") return ret_int(static_cast<s64>(parse_sig(o->path).args.size()));
        if (name == "getReturnType") {
            Sig s = parse_sig(o->path);
            return ret_obj(find_class(s.ret == 'L' ? s.ret_cls : std::string(1, s.ret)));
        }
        if (name == "isDefault" || name == "isVarArgs") return ret_int(0);
    }
    if (name == "runOnUiThread") {
        u64 r = a[0].i;
        post(g_ui_looper, 0, [r] { run_runnable(r); });
        return {};
    }
    if (is("android/os/Looper")) {
        if (name == "getMainLooper") return ret_obj(g_ui_looper_obj);
        if (name == "myLooper") return ret_obj(tl_looper ? looper_obj(tl_looper) : g_ui_looper_obj);
        if (name == "prepare" || name == "loop" || name == "quit" || name == "quitSafely") return {};
        if (name == "getThread") return ret_obj(new_obj("java/lang/Thread"));
    }
    if (is("android/view/Choreographer")) {
        if (name == "getInstance") {
            u64 c = new_obj("android/view/Choreographer");
            obj(c)->fields["looper"].i = gaddr(tl_looper ? tl_looper : g_ui_looper);
            return ret_obj(c);
        }
        if ((name == "postFrameCallback" || name == "postFrameCallbackDelayed") && o) {
            JLooper* l = o->fields.count("looper") ? gptr<JLooper>(o->fields["looper"].i) : g_ui_looper;
            u64 cb = a[0].i;
            s64 delay_ns = name == "postFrameCallbackDelayed" && a.size() > 1 ? static_cast<s64>(a[1].i) * 1000000 : 0;
            const s64 kPeriod = android::vsync_period_ns();
            s64 now = clock_now_ns(1);
            s64 due = ((now + delay_ns) / kPeriod + 1) * kPeriod;
            std::lock_guard lk(l->m);
            l->tasks.push_back({due, l->next_seq++, [cb, due] {
                                    JObj* p = obj(cb);
                                    JVal t;
                                    t.i = static_cast<u64>(due);
                                    if (is_proxy(p))
                                        invoke_proxy(p, "android/view/Choreographer$FrameCallback", "doFrame", "(J)V", {box('J', t)});
                                }});
            l->cv.notify_all();
            return {};
        }
        if (name == "removeFrameCallback") return {};
    }
    if (o && o->cls == "android/os/HandlerThread") {
        if (name == "start" && !o->fields.count("looper"))
            o->fields["looper"].i = gaddr(new_looper(o->s.empty() ? "HandlerThread" : o->s));
        if (name == "getLooper") return ret_obj(looper_obj(looper_of(self)));
        if (name == "quit" || name == "quitSafely") return ret_int(1);
        if (name == "getThreadId") return ret_int(0);
        if (name == "start") return {};
    }
    if (o && (o->cls == "java/lang/Thread" || is("java/lang/Thread")) && name == "start" && o->fields.count("target")) {
        u64 r = o->fields["target"].i;
        std::thread([r] { run_runnable(r); }).detach();
        return {};
    }
    if (is("android/os/Handler") && o) {
        JLooper* l = looper_of(o->fields.count("looper") ? o->fields["looper"].i : 0);
        if (o->fields.count("looper") && o->fields["looper"].i) l = gptr<JLooper>(o->fields["looper"].i);
        if (name == "post" || name == "postAtFrontOfQueue" || name == "postDelayed" || name == "postAtTime") {
            u64 r = a[0].i;
            s64 delay = name == "postDelayed" && a.size() > 1 ? static_cast<s64>(a[1].i) : 0;
            post(l, delay, [r] { run_runnable(r); });
            return ret_int(1);
        }
        if (name == "obtainMessage") {
            u64 msg = new_message(self, a.empty() ? 0 : static_cast<s32>(a[0].i));
            JObj* x = obj(msg);
            const auto& t = m->parsed.args;
            if (t.size() == 2) x->fields["obj"].i = a[1].i;
            if (t.size() >= 3) {
                x->fields["arg1"].i = a[1].i;
                x->fields["arg2"].i = a[2].i;
            }
            if (t.size() == 4) x->fields["obj"].i = a[3].i;
            return ret_obj(msg);
        }
        if (name == "sendMessage" || name == "sendMessageDelayed" || name == "sendMessageAtFrontOfQueue" ||
            name == "sendEmptyMessage" || name == "sendEmptyMessageDelayed") {
            bool empty = has(name, "Empty");
            u64 msg = empty ? new_message(self, static_cast<s32>(a[0].i)) : a[0].i;
            s64 delay = has(name, "Delayed") && a.size() > 1 ? static_cast<s64>(a[1].i) : 0;
            post(l, delay, [self, msg] { dispatch_message(self, msg); });
            return ret_int(1);
        }
        if (name == "getLooper") return ret_obj(looper_obj(l));
        if (name == "hasMessages" || name == "hasCallbacks") return ret_int(0);
        if (has(name, "remove")) return {};
    }
    if (is("android/os/Message")) {
        if (name == "sendToTarget" && o) {
            u64 h = o->fields["target"].i;
            JObj* ho = obj(h);
            JLooper* l = ho && ho->fields.count("looper") && ho->fields["looper"].i ? gptr<JLooper>(ho->fields["looper"].i) : g_ui_looper;
            u64 msg = self;
            post(l, 0, [h, msg] { dispatch_message(h, msg); });
            return {};
        }
        if (name == "obtain" && m->is_static) {
            u64 msg = new_message(a.empty() ? 0 : a[0].i, a.size() > 1 ? static_cast<s32>(a[1].i) : 0);
            return ret_obj(msg);
        }
        if (name == "recycle") return {};
    }

    // ---- java.lang basics ---------------------------------------------------------
    if (o && o->kind == JObj::Str) {
        if (name == "length") return ret_int(static_cast<s64>(o->s.size()));
        if (name == "toString" || name == "intern" || name == "trim") return ret_obj(self);
        if (name == "equals") return ret_int(str_of(a[0].i) == o->s);
        if (name == "isEmpty") return ret_int(o->s.empty());
        if (name == "hashCode") {
            s32 h = 0;
            for (unsigned char c : o->s) h = 31 * h + c;
            return ret_int(h);
        }
        if (name == "getBytes") {
            u64 arr = new_parray('B', o->s.size());
            std::memcpy(obj(arr)->data.data(), o->s.data(), o->s.size());
            return ret_obj(arr);
        }
        if (name == "toLowerCase" || name == "toUpperCase") {
            std::string s = o->s;
            for (auto& c : s) c = static_cast<char>(name == "toLowerCase" ? tolower(c) : toupper(c));
            return ret_obj(new_str(s));
        }
    }
    if (o && o->box) {
        if (has(name, "intValue") || has(name, "longValue") || has(name, "shortValue") || has(name, "byteValue"))
            return ret_int(o->box == 'F' || o->box == 'D' ? static_cast<s64>(o->boxed.d) : static_cast<s64>(o->boxed.i));
        if (has(name, "floatValue") || has(name, "doubleValue"))
            return ret_f(o->box == 'F' || o->box == 'D' ? o->boxed.d : static_cast<double>(static_cast<s64>(o->boxed.i)));
        if (name == "booleanValue") return ret_int(o->boxed.i != 0);
        if (name == "toString") {
            char b[64];
            if (o->box == 'F' || o->box == 'D') std::snprintf(b, sizeof b, "%g", o->boxed.d);
            else std::snprintf(b, sizeof b, "%lld", (long long)o->boxed.i);
            return ret_obj(new_str(b));
        }
    }
    if (m->is_static && (is("java/lang/Integer") || is("java/lang/Long") || is("java/lang/Boolean") || is("java/lang/Float")) &&
        name == "valueOf" && !a.empty()) {
        char t = m->parsed.args.empty() ? 'I' : m->parsed.args[0];
        if (t == 'L') return ret_obj(box(has(cls, "Float") ? 'F' : 'I', ret_int(std::atoll(arg_str(0).c_str()))));
        return ret_obj(box(t, a[0]));
    }
    if (name == "parseInt" || name == "parseLong") return ret_int(std::atoll(arg_str(0).c_str()));
    if (is("android/net/Uri") && m->is_static && (name == "encode" || name == "decode")) {
        // android.net.Uri.encode: percent-encode UTF-8 bytes except unreserved characters
        // (plus any in the optional "allow" argument). Unity's PlayerPrefs uses it for keys.
        std::string in = arg_str(0), allow = a.size() > 1 ? arg_str(1) : std::string(), out;
        if (name == "encode") {
            for (unsigned char c : in) {
                if (std::isalnum(c) || std::strchr("_-!.~'()*", c) || (c && allow.find(static_cast<char>(c)) != std::string::npos)) {
                    out.push_back(static_cast<char>(c));
                } else {
                    char b[4];
                    std::snprintf(b, sizeof b, "%%%02X", c);
                    out += b;
                }
            }
        } else {
            for (size_t i = 0; i < in.size(); i++) {
                if (in[i] == '%' && i + 2 < in.size() && std::isxdigit(static_cast<u8>(in[i + 1])) &&
                    std::isxdigit(static_cast<u8>(in[i + 2]))) {
                    out.push_back(static_cast<char>(std::strtol(in.substr(i + 1, 2).c_str(), nullptr, 16)));
                    i += 2;
                } else {
                    out.push_back(in[i]);
                }
            }
        }
        return ret_obj(new_str(out));
    }
    if (name == "getClass") return ret_obj(find_class(rcls));
    if (o && o->kind == JObj::Class && name == "getName") {
        std::string n = o->s;
        std::replace(n.begin(), n.end(), '/', '.');
        return ret_obj(new_str(n));
    }
    if (is("java/lang/System")) {
        if (name == "currentTimeMillis") return ret_int(clock_now_ns(0) / 1000000);
        if (name == "nanoTime") return ret_int(clock_now_ns(1));
        if (name == "getProperty") {
            std::string k = arg_str(0);
            if (k == "java.vm.version") return ret_obj(new_str("2.1.0"));
            if (k == "os.arch") return ret_obj(new_str("aarch64"));
            if (k == "line.separator") return ret_obj(new_str("\n"));
            return ret_obj(a.size() > 1 ? a[1].i : 0);
        }
    }
    if (is("java/lang/Thread") && name == "currentThread") return ret_obj(new_obj("java/lang/Thread"));
    if (is("java/lang/Thread") && name == "getName") return ret_obj(new_str(cpu::self()->name));
    if (is("java/lang/Thread") && name == "getId") return ret_int(cpu::self()->tid);
    if (is("android/os/Process")) {
        if (name == "myPid") return ret_int(cpu::main_tid());
        if (name == "myTid") return ret_int(cpu::self()->tid);
        if (name == "myUid") return ret_int(10100);
    }
    if (is("java/util/Locale")) {
        if (name == "getDefault") return ret_obj(new_obj("java/util/Locale"));
        if (name == "getLanguage") return ret_obj(new_str("en"));
        if (name == "getCountry") return ret_obj(new_str("US"));
        if (name == "toString" || name == "toLanguageTag") return ret_obj(new_str(name == "toString" ? "en_US" : "en-US"));
        if (has(name, "getDisplay")) return ret_obj(new_str("English"));
        if (name == "getScript" || name == "getVariant") return ret_obj(new_str(""));
    }
    if (is("java/util/TimeZone")) {
        if (name == "getDefault") return ret_obj(new_obj("java/util/TimeZone"));
        if (name == "getID") return ret_obj(new_str("UTC"));
        if (name == "getRawOffset" || name == "getOffset") return ret_int(0);
    }

    // ---- files and paths -----------------------------------------------------------------
    if (is("java/io/File")) {
        std::string p = o ? o->path : "";
        if (name == "getAbsolutePath" || name == "getPath" || name == "getCanonicalPath" || name == "toString")
            return ret_obj(new_str(p));
        if (name == "exists" || name == "isDirectory" || name == "mkdirs" || name == "mkdir" || name == "canWrite" ||
            name == "canRead")
            return ret_int(1);
        if (name == "getName") return ret_obj(new_str(p.substr(p.find_last_of('/') + 1)));
        if (name == "getFreeSpace" || name == "getUsableSpace" || name == "getTotalSpace") return ret_int(64ll << 30);
    }
    if (is("android/os/Environment")) {
        if (name == "getExternalStorageState") return ret_obj(new_str("mounted"));
        if (name == "getExternalStorageDirectory") return ret_obj(file_obj("/storage/emulated/0"));
        if (name == "getDataDirectory") return ret_obj(file_obj("/data"));
        if (name == "isExternalStorageEmulated") return ret_int(1);
        if (name == "isExternalStorageRemovable") return ret_int(0);
    }
    if (is("android/os/StatFs")) {
        if (has(name, "BlockSize")) return ret_int(4096);
        if (has(name, "Blocks") || has(name, "Bytes")) return ret_int(has(name, "Bytes") ? (32ll << 30) : (8ll << 20));
    }

    // ---- Context / Activity ----------------------------------------------------------------
    if (name == "getPackageName") return ret_obj(new_str(paths::package()));
    if (name == "getPackageCodePath" || name == "getPackageResourcePath") return ret_obj(new_str(paths::apk_path()));
    if (name == "getFilesDir") return ret_obj(file_obj(paths::files_dir()));
    if (name == "getCacheDir" || name == "getCodeCacheDir") return ret_obj(file_obj(paths::cache_dir()));
    if (name == "getDataDir") return ret_obj(file_obj("/data/user/0/" + paths::package()));
    if (name == "getExternalFilesDir") return ret_obj(file_obj(paths::external_files_dir()));
    if (name == "getExternalCacheDir") return ret_obj(file_obj("/storage/emulated/0/Android/data/" + paths::package() + "/cache"));
    if (name == "getObbDir") return ret_obj(file_obj(paths::obb_dir()));
    if (name == "getExternalFilesDirs" || name == "getObbDirs") {
        u64 arr = new_oarray("java/io/File", 1);
        obj(arr)->objs[0] = file_obj(name == "getObbDirs" ? paths::obb_dir() : paths::external_files_dir());
        return ret_obj(arr);
    }
    if (name == "getApplicationContext" || name == "getBaseContext" || name == "getApplication" || name == "getActivity" ||
        name == "getContext" || (name == "currentActivity" && m->is_static))
        return ret_obj(g_context);
    if (name == "getAssets") return ret_obj(g_assets);
    if (name == "getApplicationInfo") {
        u64 ai = new_obj("android/content/pm/ApplicationInfo");
        JObj* x = obj(ai);
        x->fields["sourceDir"].i = new_str(paths::apk_path());
        x->fields["publicSourceDir"].i = new_str(paths::apk_path());
        x->fields["nativeLibraryDir"].i = new_str("/data/app/" + paths::package() + "-1/lib/arm64");
        x->fields["dataDir"].i = new_str("/data/user/0/" + paths::package());
        x->fields["packageName"].i = new_str(paths::package());
        x->fields["targetSdkVersion"].i = 33;
        x->fields["metaData"].i = new_obj("android/os/Bundle");
        x->fields["splitSourceDirs"].i = 0;
        return ret_obj(ai);
    }
    if (name == "getPackageManager") return ret_obj(new_obj("android/content/pm/PackageManager"));
    if (name == "getPackageInfo") {
        u64 pi = new_obj("android/content/pm/PackageInfo");
        JObj* x = obj(pi);
        x->fields["versionName"].i = new_str("4.9.28163");
        x->fields["versionCode"].i = 28163;
        x->fields["packageName"].i = new_str(paths::package());
        x->fields["firstInstallTime"].i = 1700000000000ull;
        x->fields["lastUpdateTime"].i = 1700000000000ull;
        return ret_obj(pi);
    }
    if (name == "getLongVersionCode") return ret_int(28163);
    if (name == "hasSystemFeature") {
        std::string f = arg_str(0);
        bool yes = f.find("touchscreen") != std::string::npos || f.find("opengles") != std::string::npos ||
                   f.find("vulkan") != std::string::npos;
        ABR_TRACE("jni", "[jni] hasSystemFeature(%s) -> %d\n", f.c_str(), yes);
        return ret_int(yes);
    }
    if (name == "getSystemService") return ret_obj(new_obj("android/app/SystemService:" + arg_str(0)));
    if (name == "getResources") return ret_obj(new_obj("android/content/res/Resources"));
    if (name == "getConfiguration") return ret_obj(new_obj("android/content/res/Configuration"));
    if (name == "getDisplayMetrics") return ret_obj(new_obj("android/util/DisplayMetrics"));
    if (name == "getWindowManager") return ret_obj(new_obj("android/view/WindowManager"));
    if (name == "getDefaultDisplay" || name == "getDisplay") return ret_obj(new_obj("android/view/Display"));
    if (name == "getWindow") return ret_obj(new_obj("android/view/Window"));
    if (name == "getDecorView" || name == "getRootView") return ret_obj(new_obj("android/view/View"));
    if (name == "getIntent") return ret_obj(new_obj("android/content/Intent"));
    if (name == "getClassLoader") return ret_obj(new_obj("java/lang/ClassLoader"));
    if (name == "findLibrary") {
        std::string lib = "lib" + arg_str(0) + ".so";
        std::string dir = "/data/app/" + paths::package() + "-1/lib/arm64/";
        bool present = GetFileAttributesW(widen(paths::game_dir() + "\\lib\\arm64-v8a\\" + lib).c_str()) != INVALID_FILE_ATTRIBUTES;
        logf("[jni] findLibrary(%s) -> %s\n", arg_str(0).c_str(), present ? (dir + lib).c_str() : "null");
        return ret_obj(present ? new_str(dir + lib) : 0);
    }
    if (is("AlertDialog")) {
        if (name == "setTitle" || name == "setMessage") logf("[dialog] %s: %s\n", name.c_str(), arg_str(0).c_str());
        if (m->parsed.ret == 'L' && has(m->parsed.ret_cls, "Builder")) return ret_obj(self);
        if (name == "create") return ret_obj(new_obj("android/app/AlertDialog"));
    }
    if (name == "loadClass" || name == "forName") {
        std::string n = arg_str(0);
        std::replace(n.begin(), n.end(), '.', '/');
        return ret_obj(find_class(n));
    }
    if (name == "isFinishing" || name == "isDestroyed" || name == "isInMultiWindowMode" || name == "isInPictureInPictureMode")
        return ret_int(0);
    if (name == "getRequestedOrientation") return ret_int(6);  // SENSOR_LANDSCAPE

    // ---- Display / metrics ---------------------------------------------------------------------
    if (is("android/view/Display") || is("android/util/DisplayMetrics") || is("WindowManager")) {
        if (name == "getWidth" || name == "getPhysicalWidth") return ret_int(android::g_width);
        if (name == "getHeight" || name == "getPhysicalHeight") return ret_int(android::g_height);
        if (name == "getRotation" || name == "getDisplayId") return ret_int(0);
        if (name == "getRefreshRate") return ret_f(android::refresh_hz());
        if (name == "getMode") return ret_obj(new_obj("android/view/Display$Mode"));
        if (name == "getSupportedModes") {
            u64 arr = new_oarray("android/view/Display$Mode", 1);
            obj(arr)->objs[0] = new_obj("android/view/Display$Mode");
            return ret_obj(arr);
        }
        if (name == "getMetrics" || name == "getRealMetrics") {
            if (JObj* dm = obj(a[0].i)) dm->cls = "android/util/DisplayMetrics";
            return {};
        }
        if (name == "getSize" || name == "getRealSize") {
            if (JObj* p = obj(a[0].i)) {
                p->fields["x"].i = static_cast<u64>(android::g_width.load());
                p->fields["y"].i = static_cast<u64>(android::g_height.load());
            }
            return {};
        }
    }
    if (is("Display$Mode")) {
        if (name == "getPhysicalWidth") return ret_int(android::g_width);
        if (name == "getPhysicalHeight") return ret_int(android::g_height);
        if (name == "getRefreshRate") return ret_f(android::refresh_hz());
        if (name == "getModeId") return ret_int(1);
    }

    // ---- Assets ------------------------------------------------------------------------------
    if (is("android/content/res/AssetManager")) {
        if (name == "open" || name == "openFd" || name == "openNonAssetFd") {
            std::string n = arg_str(0);
            int fd = fs::open_guest(asset_guest_path(n), 0);
            ABR_TRACE("assets", "[assets] %s(%s) -> fd %d\n", name.c_str(), n.c_str(), fd);
            if (fd < 0) {
                logf("[assets] %s(%s): not found\n", name.c_str(), n.c_str());
                return ret_obj(0);
            }
            u64 h = new_obj(name == "open" ? "java/io/InputStream" : "android/content/res/AssetFileDescriptor");
            JObj* x = obj(h);
            x->fd = fd;
            x->off = 0;
            x->len = fs::size_fd(fd);
            return ret_obj(h);
        }
        if (name == "list") {
            std::vector<std::string> items;
            std::string dir = asset_host_path(arg_str(0));
            WIN32_FIND_DATAW fd;
            HANDLE hf = FindFirstFileW(widen(dir + "\\*").c_str(), &fd);
            if (hf != INVALID_HANDLE_VALUE) {
                do {
                    std::string n = narrow_w(fd.cFileName);
                    if (n != "." && n != "..") items.push_back(n);
                } while (FindNextFileW(hf, &fd));
                FindClose(hf);
            }
            return ret_obj(string_array(items));
        }
    }
    if (is("android/content/res/AssetFileDescriptor")) {
        if (name == "getFileDescriptor" || name == "getParcelFileDescriptor") {
            u64 h = new_obj("java/io/FileDescriptor");
            obj(h)->fields["descriptor"].i = static_cast<u64>(o ? o->fd : -1);
            obj(h)->fd = o ? o->fd : -1;
            return ret_obj(h);
        }
        if (name == "getStartOffset") return ret_int(0);
        if (name == "getLength" || name == "getDeclaredLength") return ret_int(o ? o->len : 0);
        if (name == "close") {
            if (o && o->fd >= 0) fs::close_fd(o->fd), o->fd = -1;
            return {};
        }
    }
    if (is("java/io/FileDescriptor") || is("ParcelFileDescriptor")) {
        if (name == "getFd" || name == "getInt$") return ret_int(o ? o->fd : -1);
    }
    if (is("java/io/InputStream")) {
        if (!o) return ret_int(-1);
        if (name == "available") return ret_int(std::max<s64>(0, o->len - o->off));
        if (name == "skip") {
            s64 n = std::min<s64>(static_cast<s64>(a[0].i), o->len - o->off);
            o->off += n;
            return ret_int(n);
        }
        if (name == "close") {
            if (o->fd >= 0) fs::close_fd(o->fd), o->fd = -1;
            return {};
        }
        if (name == "markSupported") return ret_int(0);
        if (name == "read") {
            if (m->parsed.args.empty()) {
                u8 b;
                return ret_int(stream_read(o, &b, 1) == 1 ? b : -1);
            }
            JObj* arr = obj(a[0].i);
            if (!arr) return ret_int(-1);
            s64 off = 0, len = arr->len;
            if (m->parsed.args.size() >= 3) {
                off = static_cast<s32>(a[1].i);
                len = static_cast<s32>(a[2].i);
            }
            return ret_int(stream_read(o, arr->data.data() + off, len));
        }
    }

    // ---- SharedPreferences ---------------------------------------------------------------------
    if (name == "getSharedPreferences" || name == "getDefaultSharedPreferences" || name == "getPreferences") {
        u64 h = new_obj("android/content/SharedPreferences");
        obj(h)->prefs = name == "getSharedPreferences" ? arg_str(0) : paths::package() + "_preferences";
        return ret_obj(h);
    }
    if (is("SharedPreferences") && o) {
        std::lock_guard lk(g_mutex);
        Prefs& p = prefs(o->prefs);
        std::string k = arg_str(0);
        if (name == "edit") {
            u64 e = new_obj("android/content/SharedPreferences$Editor");
            obj(e)->prefs = o->prefs;
            return ret_obj(e);
        }
        if (name == "contains") return ret_int(p.kv.count(k));
        if (name == "getAll") {
            u64 mp = new_obj("java/util/HashMap");
            for (auto& [key, v] : p.kv) obj(mp)->entries.push_back({key, ret_obj(prefs_value_obj(v))});
            return ret_obj(mp);
        }
        auto it = p.kv.find(k);
        auto typed = [&](const char* types) { return it != p.kv.end() && std::strchr(types, it->second.first); };
        if (name == "getString") return ret_obj(typed("S") ? new_str(it->second.second) : a[1].i);
        if (name == "getInt" || name == "getLong")
            return typed("IJ") ? ret_int(std::strtoll(it->second.second.c_str(), nullptr, 10)) : a[1];
        if (name == "getBoolean") return typed("Z") ? ret_int(it->second.second == "1") : a[1];
        if (name == "getFloat") return typed("F") ? ret_f(std::strtod(it->second.second.c_str(), nullptr)) : a[1];
        if (name == "putString") p.kv[k] = {'S', arg_str(1)};
        else if (name == "putInt") p.kv[k] = {'I', std::to_string(static_cast<s32>(a[1].i))};
        else if (name == "putLong") p.kv[k] = {'J', std::to_string(static_cast<s64>(a[1].i))};
        else if (name == "putBoolean") p.kv[k] = {'Z', a[1].i ? "1" : "0"};
        else if (name == "putFloat") {
            char b[64];
            std::snprintf(b, sizeof b, "%.9g", a[1].d);
            p.kv[k] = {'F', b};
        } else if (name == "remove") p.kv.erase(k);
        else if (name == "clear") p.kv.clear();
        else if (name == "apply" || name == "commit") {
            save_prefs(o->prefs);
            return ret_int(1);
        }
        if (m->parsed.ret == 'L') return ret_obj(self);
        return {};
    }

    // ---- java.util collections (used by prefs getAll) ---------------------------------------------
    if (o && (is("java/util/HashMap") || is("java/util/Map") || is("java/util/Set") || is("java/util/Iterator") ||
              is("Map$Entry"))) {
        if (name == "size") return ret_int(static_cast<s64>(o->entries.size()));
        if (name == "isEmpty") return ret_int(o->entries.empty());
        if (name == "entrySet" || name == "keySet") {
            u64 s = new_obj(name == "entrySet" ? "java/util/Set" : "java/util/KeySet");
            obj(s)->entries = o->entries;
            return ret_obj(s);
        }
        if (name == "iterator") {
            u64 it = new_obj(has(o->cls, "KeySet") ? "java/util/KeyIterator" : "java/util/Iterator");
            obj(it)->entries = o->entries;
            return ret_obj(it);
        }
        if (name == "hasNext") return ret_int(o->cursor < o->entries.size());
        if (name == "next") {
            if (o->cursor >= o->entries.size()) return ret_obj(0);
            auto& e = o->entries[o->cursor++];
            if (has(o->cls, "KeyIterator")) return ret_obj(new_str(e.first));
            u64 en = new_obj("java/util/Map$Entry");
            obj(en)->entries = {e};
            return ret_obj(en);
        }
        if (name == "getKey") return ret_obj(o->entries.empty() ? 0 : new_str(o->entries[0].first));
        if (name == "getValue") return ret_obj(o->entries.empty() ? 0 : o->entries[0].second.i);
        if (name == "get") {
            std::string k = arg_str(0);
            for (auto& e : o->entries)
                if (e.first == k) return ret_obj(e.second.i);
            return ret_obj(0);
        }
        if (name == "containsKey") {
            std::string k = arg_str(0);
            for (auto& e : o->entries)
                if (e.first == k) return ret_int(1);
            return ret_int(0);
        }
        if (name == "put") {
            o->entries.push_back({arg_str(0), a[1]});
            return ret_obj(0);
        }
    }

    // ---- Bundles / intents: always return the supplied default ------------------------------------
    if (is("android/os/Bundle") || is("android/content/Intent")) {
        if (name == "containsKey" || name == "hasExtra") return ret_int(0);
        if (has(name, "get") && a.size() >= 2) return a[1];
        if (has(name, "get") && m->parsed.ret == 'L') return ret_obj(0);
    }

    // ---- Configuration / misc services ----------------------------------------------------------------
    if (is("FmodAndroidAudioManager")) {
        if (name == "getInstance") return ret_obj(new_obj("org/fmod/FmodAndroidAudioManager"));
        if (name == "isBuiltinSpeakerDevice") return ret_int(0);
    }
    if (is("android/media/AudioManager") || is("SystemService:audio")) {
        if (name == "getProperty") {
            std::string k = arg_str(0);
            if (has(k, "SAMPLE_RATE")) return ret_obj(new_str("48000"));
            if (has(k, "FRAMES_PER_BUFFER")) return ret_obj(new_str("256"));
            return ret_obj(0);
        }
        if (name == "getStreamVolume") return ret_int(10);
        if (name == "getStreamMaxVolume") return ret_int(15);
        if (name == "getRingerMode") return ret_int(2);
        if (name == "isMusicActive" || name == "isWiredHeadsetOn" || name == "isBluetoothA2dpOn") return ret_int(0);
    }
    if (is("android/app/ActivityManager") || is("SystemService:activity")) {
        if (name == "getMemoryClass" || name == "getLargeMemoryClass") return ret_int(512);
        if (name == "isLowRamDevice") return ret_int(0);
        if (name == "getMemoryInfo") {
            if (JObj* mi = obj(a[0].i)) {
                MEMORYSTATUSEX ms{sizeof ms};
                GlobalMemoryStatusEx(&ms);
                mi->fields["totalMem"].i = ms.ullTotalPhys;
                mi->fields["availMem"].i = ms.ullAvailPhys;
                mi->fields["threshold"].i = 256ull << 20;
            }
            return {};
        }
    }
    if (is("ConnectivityManager") || is("SystemService:connectivity")) {
        if (name == "getActiveNetworkInfo" || name == "getActiveNetwork" || name == "getNetworkCapabilities") return ret_obj(0);
    }
    if (is("android/provider/Settings")) {
        if (name == "getString") return ret_obj(new_str(arg_str(1) == "android_id" ? "0123456789abcdef" : ""));
        if (name == "getInt" || name == "getFloat") return a.size() > 2 ? a[2] : ret_int(0);
    }

    // ---- input ---------------------------------------------------------------------------------------
    if (is("android/view/MotionEvent") && name == "obtain" && m->is_static && m->parsed.args.size() == 1) {
        std::lock_guard lk(g_motion_mutex);
        auto it = g_motion.find(a[0].i);
        if (it == g_motion.end()) return ret_obj(a[0].i);
        u64 copy = new_obj("android/view/MotionEvent");
        g_motion[copy] = it->second;
        return ret_obj(copy);
    }
    if (is("android/view/MotionEvent") && name == "recycle") {
        std::lock_guard lk(g_motion_mutex);
        if (std::count(std::begin(g_motion_ring), std::end(g_motion_ring), self) == 0) g_motion.erase(self);
        return {};
    }
    if (o && is("android/view/MotionEvent")) {
        std::lock_guard lk(g_motion_mutex);
        auto it = g_motion.find(self);
        if (it != g_motion.end()) {
            Motion& ev = it->second;
            int idx = m->parsed.args.empty() ? 0 : static_cast<s32>(a[0].i);
            if (idx < 0 || idx >= static_cast<int>(ev.ptrs.size())) idx = 0;
            const Pointer& pt = ev.ptrs[idx];
            if (name == "getAction") return ret_int(ev.action | (ev.index << 8));
            if (name == "getActionMasked") return ret_int(ev.action);
            if (name == "getActionIndex") return ret_int(ev.index);
            if (name == "getPointerCount") return ret_int(static_cast<s64>(ev.ptrs.size()));
            if (name == "getPointerId") return ret_int(pt.id);
            if (name == "findPointerIndex") {
                for (size_t i = 0; i < ev.ptrs.size(); i++)
                    if (ev.ptrs[i].id == static_cast<s32>(a[0].i)) return ret_int(static_cast<s64>(i));
                return ret_int(-1);
            }
            if (name == "getX" || name == "getRawX") return ret_f(pt.x);
            if (name == "getY" || name == "getRawY") return ret_f(pt.y);
            if (name == "getAxisValue") {
                int axis = static_cast<s32>(a[0].i);
                const Pointer& p2 = ev.ptrs[a.size() > 1 && static_cast<s32>(a[1].i) < static_cast<int>(ev.ptrs.size()) ? static_cast<s32>(a[1].i) : 0];
                if (axis == 0) return ret_f(p2.x);
                if (axis == 1) return ret_f(p2.y);
                if (axis == 2) return ret_f(1.0);
                return ret_f(0.0);
            }
            if (name == "getPressure" || name == "getSize") return ret_f(name == "getPressure" ? 1.0 : 0.1);
            if (name == "getTouchMajor" || name == "getTouchMinor") return ret_f(10.0);
            if (name == "getToolType") return ret_int(1);  // TOOL_TYPE_FINGER
            if (name == "getSource") return ret_int(0x1002);  // SOURCE_TOUCHSCREEN
            if (name == "getDeviceId") return ret_int(1);
            if (name == "getEventTime" || name == "getDownTime") return ret_int(ev.time_ns / 1000000);
            if (name == "getEventTimeNano") return ret_int(ev.time_ns);
            if (name == "getHistorySize" || name == "getMetaState" || name == "getButtonState" || name == "getFlags" ||
                name == "getEdgeFlags")
                return ret_int(0);
        }
    }
    if (is("android/view/InputDevice")) {
        if (name == "getDevice") return ret_obj(new_obj("android/view/InputDevice"));
        if (name == "getSources") return ret_int(0x1002);
        if (name == "getName") return ret_obj(new_str("touchscreen"));
        if (name == "getDeviceIds") {
            u64 arr = new_parray('I', 1);
            *reinterpret_cast<s32*>(obj(arr)->data.data()) = 1;
            return ret_obj(arr);
        }
    }

    // ---- Unity player / MetalBridge host ------------------------------------------------------------
    if (is("UnityPlayer") || is("metalbridge") || is("PortActivity")) {
        if (name == "getSplashMode" || name == "getSplashEnabled") return ret_int(0);
        if (has(name, "isUaaLUseCase") || name == "skipPermissionsDialog" || has(name, "LaunchedFromNotification")) return ret_int(0);
        if (name == "getLaunchURL") return ret_obj(0);
        if (name == "getView" || name == "getFrameLayout") return ret_obj(new_obj("android/view/View"));
        if (name == "loadLibrary") return ret_int(1);
        if (name == "getSettings") return ret_obj(new_obj("android/os/Bundle"));
    }
    if (name == "getPackageNameForProcess") return ret_obj(new_str(paths::package()));
    if (name == "toString") return ret_obj(new_str(rcls));
    if (name == "hashCode") return ret_int(static_cast<s64>(self & 0x7fffffff));
    if (name == "equals") return ret_int(!a.empty() && a[0].i == self);
    return default_return(m);
}

JVal get_field(u64 self, const FieldId* f) {
    JObj* o = obj(self);
    const std::string& n = f->name;
    if (!f->is_static && o) {
        auto it = o->fields.find(n);
        if (it != o->fields.end()) return it->second;
    }
    if (f->is_static) {
        std::lock_guard lk(g_mutex);
        auto it = g_static_fields.find(f->cls + "." + n);
        if (it != g_static_fields.end()) return it->second;
    }
    const std::string& cls = o && !f->is_static ? o->cls : f->cls;
    if (has(cls, "DisplayMetrics")) {
        if (n == "widthPixels") return ret_int(android::g_width);
        if (n == "heightPixels") return ret_int(android::g_height);
        if (n == "densityDpi") return ret_int(240);
        if (n == "density" || n == "scaledDensity") return ret_f(1.5);
        if (n == "xdpi" || n == "ydpi") return ret_f(240.0);
    }
    if (has(cls, "Configuration")) {
        if (n == "orientation") return ret_int(2);
        if (n == "screenLayout") return ret_int(0x13);
        if (n == "uiMode") return ret_int(0x11);
        if (n == "keyboard" || n == "navigation") return ret_int(1);
        if (n == "touchscreen") return ret_int(3);
        if (n == "densityDpi") return ret_int(240);
        if (n == "screenWidthDp") return ret_int(android::g_width * 2 / 3);
        if (n == "screenHeightDp") return ret_int(android::g_height * 2 / 3);
        if (n == "locale") return ret_obj(new_obj("java/util/Locale"));
        if (n == "fontScale") return ret_f(1.0);
    }
    if (has(f->cls, "android/os/Build")) {
        if (n == "SDK_INT") return ret_int(33);
        if (n == "PREVIEW_SDK_INT") return ret_int(0);
        static const std::map<std::string, std::string> s = {
            {"RELEASE", "13"}, {"MODEL", "Windows PC"}, {"MANUFACTURER", "abreloaded"}, {"BRAND", "abreloaded"},
            {"DEVICE", "windows"}, {"PRODUCT", "windows"}, {"BOARD", "windows"}, {"HARDWARE", "windows"},
            {"FINGERPRINT", "abreloaded/windows/windows:13/TQ3A/1:user/release-keys"}, {"CODENAME", "REL"},
            {"INCREMENTAL", "1"}, {"ID", "TQ3A"}, {"TYPE", "user"}, {"TAGS", "release-keys"}, {"HOST", "localhost"},
            {"CPU_ABI", "arm64-v8a"}, {"CPU_ABI2", ""}, {"SERIAL", "unknown"}, {"DISPLAY", "TQ3A"}};
        auto it = s.find(n);
        if (it != s.end()) return ret_obj(new_str(it->second));
        if (n == "SUPPORTED_ABIS" || n == "SUPPORTED_64_BIT_ABIS") return ret_obj(string_array({"arm64-v8a"}));
        if (n == "SUPPORTED_32_BIT_ABIS") return ret_obj(string_array({}));
    }
    if (has(f->cls, "MediaCodecInfo$CodecCapabilities")) {
        static const std::map<std::string, s32> c = {
            {"COLOR_FormatYUV420Planar", 19}, {"COLOR_FormatYUV420PackedPlanar", 20},
            {"COLOR_FormatYUV420SemiPlanar", 21}, {"COLOR_FormatYUV420PackedSemiPlanar", 39},
            {"COLOR_TI_FormatYUV420PackedSemiPlanar", 0x7f000100}, {"COLOR_QCOM_FormatYUV420SemiPlanar", 0x7fa30c00},
            {"COLOR_FormatSurface", 0x7f000789}, {"COLOR_FormatYUV420Flexible", 0x7f420888}};
        auto it = c.find(n);
        if (it != c.end()) return ret_int(it->second);
    }
    if (n == "descriptor" && o) return ret_int(o->fd);
    if (f->sig == "Ljava/lang/String;") return ret_obj(new_str(""));
    ABR_TRACE("jni", "[jni] default field %s.%s %s\n", f->cls.c_str(), n.c_str(), f->sig.c_str());
    return {};
}

void set_field(u64 self, const FieldId* f, JVal v) {
    if (f->is_static) {
        std::lock_guard lk(g_mutex);
        g_static_fields[f->cls + "." + f->name] = v;
        return;
    }
    if (JObj* o = obj(self)) o->fields[f->name] = v;
}

// =============================================================================
// Argument decoding
enum class ArgForm { Var, VaList, Array };

std::vector<JVal> decode_args(const Sig& sig, cpu::Regs& r, int fixed, ArgForm form) {
    std::vector<JVal> out;
    if (form == ArgForm::Array) {
        u64 p = r.x(fixed);
        for (char t : sig.args) {
            JVal v;
            u64 raw = p ? *gptr<u64>(p) : 0;
            p += 8;
            switch (t) {
            case 'F': v.d = std::bit_cast<float>(static_cast<u32>(raw)); break;
            case 'D': v.d = std::bit_cast<double>(raw); break;
            case 'Z': case 'B': v.i = static_cast<u64>(static_cast<s64>(static_cast<s8>(raw))); break;
            case 'C': v.i = static_cast<u16>(raw); break;
            case 'S': v.i = static_cast<u64>(static_cast<s64>(static_cast<s16>(raw))); break;
            case 'I': v.i = static_cast<u64>(static_cast<s64>(static_cast<s32>(raw))); break;
            default: v.i = raw; break;
            }
            out.push_back(v);
        }
        return out;
    }
    abi::ArgCursor cur(r, fixed);
    abi::RegVarArgs regs(cur);
    abi::GuestVaArgs* va = nullptr;
    std::unique_ptr<abi::GuestVaArgs> va_holder;
    if (form == ArgForm::VaList) {
        va_holder = std::make_unique<abi::GuestVaArgs>(r.x(fixed));
        va = va_holder.get();
    }
    abi::VarArgs& src = va ? static_cast<abi::VarArgs&>(*va) : static_cast<abi::VarArgs&>(regs);
    for (char t : sig.args) {
        JVal v;
        if (t == 'F' || t == 'D') v.d = src.next_double();  // floats are promoted to double in varargs
        else if (t == 'J' || t == 'L') v.i = src.next_int();
        else v.i = static_cast<u64>(static_cast<s64>(static_cast<s32>(src.next_int())));
        out.push_back(v);
    }
    return out;
}

void set_jret(cpu::Regs& r, char t, JVal v) {
    switch (t) {
    case 'F': r.set_s(0, static_cast<float>(v.d)); break;
    case 'D': r.set_d(0, v.d); break;
    case 'Z': r.set_x(0, v.i ? 1 : 0); break;
    case 'V': break;
    default: r.set_x(0, v.i); break;
    }
}

// =============================================================================
// JNIEnv function implementations (raw SVC handlers)
#define ENV_FN(name) void env_##name(cpu::Regs& r, void*)

ENV_FN(GetVersion) { r.set_x(0, 0x00010006); }
ENV_FN(FindClass) {
    std::string n = gstr(r.x(1));
    ABR_TRACE("jni", "[jni] FindClass %s\n", n.c_str());
    r.set_x(0, find_class(n));
}
ENV_FN(GetSuperclass) { r.set_x(0, find_class("java/lang/Object")); }
ENV_FN(IsAssignableFrom) { r.set_x(0, 1); }
ENV_FN(Zero) { r.set_x(0, 0); }
ENV_FN(Throw) {
    logf("[jni] guest threw a Java exception (ignored)\n");
    r.set_x(0, 0);
}
ENV_FN(ThrowNew) {
    logf("[jni] ThrowNew(%s) ignored\n", r.x(2) ? gstr(r.x(2)) : "");
    r.set_x(0, 0);
}
ENV_FN(FatalError) {
    cpu::dump_current("JNI FatalError");
    fatal("JNI FatalError: %s", gstr(r.x(1)));
}
ENV_FN(Identity1) { r.set_x(0, r.x(1)); }
ENV_FN(Void) {}
ENV_FN(IsSameObject) { r.set_x(0, r.x(1) == r.x(2)); }
ENV_FN(AllocObject) {
    JObj* c = obj(r.x(1));
    r.set_x(0, new_obj(c ? c->s : "java/lang/Object"));
}
ENV_FN(GetObjectClass) {
    JObj* o = obj(r.x(1));
    r.set_x(0, find_class(o ? o->cls : "java/lang/Object"));
}
ENV_FN(IsInstanceOf) {
    JObj* o = obj(r.x(1));
    JObj* c = obj(r.x(2));
    if (!o || !c) {
        r.set_x(0, 0);
        return;
    }
    const std::string& want = c->s;
    bool yes = o->cls == want || want == "java/lang/Object";
    if (has(want, "MotionEvent") || has(want, "KeyEvent")) yes = o->cls == want;
    else if (!yes) yes = has(o->cls, want.substr(want.find_last_of('/') + 1).c_str());
    r.set_x(0, yes);
}

MethodId* method_id(u64 clazz, const char* name, const char* sig, bool is_static) {
    JObj* c = obj(clazz);
    std::string cls = c ? (c->kind == JObj::Class ? c->s : c->cls) : "?";
    std::string key = std::string(is_static ? "S:" : "I:") + cls + "." + name + sig;
    std::lock_guard lk(g_mutex);
    auto& m = g_methods[key];
    if (!m) m = new MethodId{cls, name, sig, is_static, parse_sig(sig)};
    return m;
}
ENV_FN(GetMethodID) { r.set_x(0, gaddr(method_id(r.x(1), gstr(r.x(2)), gstr(r.x(3)), false))); }
ENV_FN(GetStaticMethodID) { r.set_x(0, gaddr(method_id(r.x(1), gstr(r.x(2)), gstr(r.x(3)), true))); }
FieldId* field_id(u64 clazz, const char* name, const char* sig, bool is_static) {
    JObj* c = obj(clazz);
    std::string cls = c ? (c->kind == JObj::Class ? c->s : c->cls) : "?";
    std::string key = std::string(is_static ? "S:" : "I:") + cls + "." + name + ":" + sig;
    std::lock_guard lk(g_mutex);
    auto& f = g_fields[key];
    if (!f) f = new FieldId{cls, name, sig, is_static};
    return f;
}
ENV_FN(GetFieldID) { r.set_x(0, gaddr(field_id(r.x(1), gstr(r.x(2)), gstr(r.x(3)), false))); }
ENV_FN(GetStaticFieldID) { r.set_x(0, gaddr(field_id(r.x(1), gstr(r.x(2)), gstr(r.x(3)), true))); }

// Call<Type>Method{,V,A}: (env, obj, mid, ...) ; CallNonvirtual: (env, obj, cls, mid, ...) ;
// CallStatic: (env, cls, mid, ...).
template <int Fixed, int MidReg, ArgForm Form>
void call_handler(cpu::Regs& r, void*) {
    auto* m = gptr<MethodId>(r.x(MidReg));
    if (!m) {
        static std::atomic<int> dumps{0};
        if (dumps++ == 0) cpu::dump_current("JNI call with NULL methodID");
        ABR_TRACE("jni", "[jni] call with NULL methodID from %s\n", cpu::describe_addr(r.lr()).c_str());
        r.set_x(0, 0);
        return;
    }
    std::vector<JVal> args = decode_args(m->parsed, r, Fixed, Form);
    JVal v = call(r.x(1), m, args);
    set_jret(r, m->parsed.ret, v);
}

template <ArgForm Form>
void new_object_handler(cpu::Regs& r, void*) {
    auto* m = gptr<MethodId>(r.x(2));
    JObj* c = obj(r.x(1));
    std::string cls = c ? c->s : "java/lang/Object";
    std::vector<JVal> args = m ? decode_args(m->parsed, r, 3, Form) : std::vector<JVal>{};
    ABR_TRACE("jni", "[jni] NewObject %s%s\n", cls.c_str(), m ? m->sig.c_str() : "");
    if (cls == "java/lang/String" && m && !args.empty()) {
        JObj* b = obj(args[0].i);
        std::string s;
        if (b && b->kind == JObj::PArr) {
            s64 off = 0, len = b->len;
            if (m->parsed.args.size() >= 3 && m->parsed.args[1] == 'I') {
                off = static_cast<s32>(args[1].i);
                len = static_cast<s32>(args[2].i);
            }
            s.assign(reinterpret_cast<const char*>(b->data.data()) + off, static_cast<size_t>(len));
        } else if (b && b->kind == JObj::Str) {
            s = b->s;
        }
        r.set_x(0, new_str(s));
        return;
    }
    u64 o = new_obj(cls);
    if (m && (has(cls, "Integer") || has(cls, "Long") || has(cls, "Float") || has(cls, "Boolean") || has(cls, "Double")) &&
        !args.empty()) {
        obj(o)->box = m->parsed.args[0];
        obj(o)->boxed = args[0];
    }
    if (cls == "java/io/File" && !args.empty()) {
        std::string p = str_of(args[0].i);
        if (args.size() > 1) {
            JObj* parent = obj(args[0].i);
            p = (parent && parent->cls == "java/io/File" ? parent->path : p) + "/" + str_of(args[1].i);
        }
        obj(o)->path = p;
    }
    if (m && (cls == "android/os/Handler" || cls == "android/os/HandlerThread" || cls == "java/lang/Thread")) {
        JObj* x = obj(o);
        for (size_t i = 0; i < args.size() && i < m->parsed.args.size(); i++) {
            if (m->parsed.args[i] != 'L') continue;
            JObj* arg = obj(args[i].i);
            if (!arg) continue;
            if (arg->cls == "android/os/Looper") x->fields["looper"] = arg->fields["looper"];
            else if (is_proxy(arg)) x->fields[cls == "java/lang/Thread" ? "target" : "callback"].i = args[i].i;
            else if (arg->kind == JObj::Str) x->s = arg->s;
        }
    }
    r.set_x(0, o);
}

template <char T>
void get_field_handler(cpu::Regs& r, void*) {
    JVal v = get_field(r.x(1), gptr<FieldId>(r.x(2)));
    set_jret(r, T, v);
}
template <char T>
void set_field_handler(cpu::Regs& r, void*) {
    JVal v;
    if (T == 'F') v.d = r.s(0);
    else if (T == 'D') v.d = r.d(0);
    else v.i = r.x(3);
    set_field(r.x(1), gptr<FieldId>(r.x(2)), v);
}

// Strings
ENV_FN(NewString) {
    const u16* p = gptr<u16>(r.x(1));
    std::wstring w(reinterpret_cast<const wchar_t*>(p), static_cast<size_t>(r.x(2) & 0xffffffff));
    r.set_x(0, new_str(narrow_w(w)));
}
ENV_FN(NewStringUTF) { r.set_x(0, r.x(1) ? new_str(gstr(r.x(1))) : 0); }
std::u16string& utf16(JObj* o) {
    if (o->s16.empty() && !o->s.empty()) {
        std::wstring w = widen(o->s);
        o->s16.assign(w.begin(), w.end());
    }
    return o->s16;
}
ENV_FN(GetStringLength) {
    JObj* o = obj(r.x(1));
    r.set_x(0, o ? utf16(o).size() : 0);
}
ENV_FN(GetStringChars) {
    JObj* o = obj(r.x(1));
    if (r.x(2)) *gptr<u8>(r.x(2)) = 0;
    if (!o) {
        r.set_x(0, 0);
        return;
    }
    utf16(o).reserve(utf16(o).size() + 1);
    r.set_x(0, gaddr(utf16(o).c_str()));
}
ENV_FN(GetStringUTFLength) {
    JObj* o = obj(r.x(1));
    r.set_x(0, o ? o->s.size() : 0);
}
ENV_FN(GetStringUTFChars) {
    JObj* o = obj(r.x(1));
    if (r.x(2)) *gptr<u8>(r.x(2)) = 0;
    r.set_x(0, o ? gaddr(o->s.c_str()) : 0);
}
ENV_FN(GetStringRegion) {
    JObj* o = obj(r.x(1));
    if (!o) return;
    auto& s = utf16(o);
    std::memcpy(gptr<void>(r.x(4)), s.data() + r.x(2), (r.x(3) & 0xffffffff) * 2);
}
ENV_FN(GetStringUTFRegion) {
    JObj* o = obj(r.x(1));
    if (!o) return;
    std::wstring w(utf16(o).begin() + r.x(2), utf16(o).begin() + r.x(2) + (r.x(3) & 0xffffffff));
    std::string s = narrow_w(w);
    std::memcpy(gptr<void>(r.x(4)), s.c_str(), s.size() + 1);
}

// Arrays
ENV_FN(GetArrayLength) {
    JObj* o = obj(r.x(1));
    r.set_x(0, o ? static_cast<u64>(o->len) : 0);
}
ENV_FN(NewObjectArray) {
    JObj* c = obj(r.x(2));
    u64 a = new_oarray(c ? c->s : "java/lang/Object", r.x(1) & 0xffffffff);
    for (auto& e : obj(a)->objs) e = r.x(3);
    r.set_x(0, a);
}
ENV_FN(GetObjectArrayElement) {
    JObj* o = obj(r.x(1));
    u64 i = r.x(2) & 0xffffffff;
    r.set_x(0, o && i < o->objs.size() ? o->objs[i] : 0);
}
ENV_FN(SetObjectArrayElement) {
    JObj* o = obj(r.x(1));
    u64 i = r.x(2) & 0xffffffff;
    if (o && i < o->objs.size()) o->objs[i] = r.x(3);
}
template <char T>
void new_parray_handler(cpu::Regs& r, void*) {
    r.set_x(0, new_parray(T, r.x(1) & 0xffffffff));
}
ENV_FN(GetArrayElements) {
    JObj* o = obj(r.x(1));
    if (r.x(2)) *gptr<u8>(r.x(2)) = 0;
    r.set_x(0, o ? gaddr(o->data.data()) : 0);
}
int elem_size(char t) { return t == 'J' || t == 'D' ? 8 : t == 'I' || t == 'F' ? 4 : t == 'C' || t == 'S' ? 2 : 1; }
ENV_FN(GetArrayRegion) {
    JObj* o = obj(r.x(1));
    if (!o) return;
    int es = elem_size(o->elem);
    std::memcpy(gptr<void>(r.x(4)), o->data.data() + (r.x(2) & 0xffffffff) * es, (r.x(3) & 0xffffffff) * es);
}
ENV_FN(SetArrayRegion) {
    JObj* o = obj(r.x(1));
    if (!o) return;
    int es = elem_size(o->elem);
    std::memcpy(o->data.data() + (r.x(2) & 0xffffffff) * es, gptr<void>(r.x(4)), (r.x(3) & 0xffffffff) * es);
}

// Natives
ENV_FN(RegisterNatives) {
    JObj* c = obj(r.x(1));
    std::string cls = c ? c->s : "?";
    u64 methods = r.x(2);
    int n = static_cast<s32>(r.x(3));
    std::lock_guard lk(g_mutex);
    for (int i = 0; i < n; i++) {
        u64* e = gptr<u64>(methods + i * 24ull);
        std::string key = cls + "." + gstr(e[0]);
        g_natives[key] = e[2];
        ABR_TRACE("natives", "[jni] RegisterNatives %s%s -> %s\n", key.c_str(), gstr(e[1]), cpu::describe_addr(e[2]).c_str());
    }
    r.set_x(0, 0);
}
ENV_FN(GetJavaVM) {
    *gptr<u64>(r.x(1)) = g_vm;
    r.set_x(0, 0);
}
ENV_FN(GetDirectBufferAddress) {
    JObj* o = obj(r.x(1));
    r.set_x(0, o ? o->fields["address"].i : 0);
}
ENV_FN(GetDirectBufferCapacity) {
    JObj* o = obj(r.x(1));
    r.set_x(0, o ? o->fields["capacity"].i : 0);
}
ENV_FN(NewDirectByteBuffer) {
    u64 b = new_obj("java/nio/DirectByteBuffer");
    obj(b)->fields["address"].i = r.x(1);
    obj(b)->fields["capacity"].i = r.x(2);
    r.set_x(0, b);
}
ENV_FN(GetObjectRefType) { r.set_x(0, 2); }  // JNIGlobalRefType
ENV_FN(FromReflectedMethod) {
    JObj* o = obj(r.x(1));
    r.set_x(0, o ? o->fields["mid"].i : 0);
}
ENV_FN(FromReflectedField) {
    JObj* o = obj(r.x(1));
    r.set_x(0, o ? o->fields["fid"].i : 0);
}
ENV_FN(ToReflectedMethod) {
    u64 m = new_obj("java/lang/reflect/Method");
    obj(m)->fields["mid"].i = r.x(2);
    r.set_x(0, m);
}
ENV_FN(ToReflectedField) {
    u64 f = new_obj("java/lang/reflect/Field");
    obj(f)->fields["fid"].i = r.x(2);
    r.set_x(0, f);
}

// JavaVM
void vm_GetEnv(cpu::Regs& r, void*) {
    *gptr<u64>(r.x(1)) = g_env;
    r.set_x(0, 0);
}
void vm_Attach(cpu::Regs& r, void*) {
    if (r.x(1)) *gptr<u64>(r.x(1)) = g_env;
    r.set_x(0, 0);
}
void vm_Zero(cpu::Regs& r, void*) { r.set_x(0, 0); }

u64 stub(const char* name, cpu::SvcFn fn) { return cpu::svc_stub(cpu::register_svc(name, fn, nullptr)); }

}  // namespace

// =============================================================================
void init() {
    static u64 env_table[233];
    static u64 vm_table[8];
    static u64 env_ptr, vm_ptr;
    auto set = [](int i, const char* n, cpu::SvcFn f) { env_table[i] = stub(n, f); };
    for (int i = 4; i < 233; i++) {
        char* n = static_cast<char*>(mem::gmalloc(24));
        std::snprintf(n, 24, "JNIEnv[%d]", i);
        env_table[i] = stub(n, &env_Zero);
    }
    set(4, "GetVersion", &env_GetVersion);
    set(6, "FindClass", &env_FindClass);
    set(7, "FromReflectedMethod", &env_FromReflectedMethod);
    set(8, "FromReflectedField", &env_FromReflectedField);
    set(9, "ToReflectedMethod", &env_ToReflectedMethod);
    set(10, "GetSuperclass", &env_GetSuperclass);
    set(11, "IsAssignableFrom", &env_IsAssignableFrom);
    set(12, "ToReflectedField", &env_ToReflectedField);
    set(13, "Throw", &env_Throw);
    set(14, "ThrowNew", &env_ThrowNew);
    set(15, "ExceptionOccurred", &env_Zero);
    set(16, "ExceptionDescribe", &env_Void);
    set(17, "ExceptionClear", &env_Void);
    set(18, "FatalError", &env_FatalError);
    set(19, "PushLocalFrame", &env_Zero);
    set(20, "PopLocalFrame", &env_Identity1);
    set(21, "NewGlobalRef", &env_Identity1);
    set(22, "DeleteGlobalRef", &env_Void);
    set(23, "DeleteLocalRef", &env_Void);
    set(24, "IsSameObject", &env_IsSameObject);
    set(25, "NewLocalRef", &env_Identity1);
    set(26, "EnsureLocalCapacity", &env_Zero);
    set(27, "AllocObject", &env_AllocObject);
    set(28, "NewObject", &new_object_handler<ArgForm::Var>);
    set(29, "NewObjectV", &new_object_handler<ArgForm::VaList>);
    set(30, "NewObjectA", &new_object_handler<ArgForm::Array>);
    set(31, "GetObjectClass", &env_GetObjectClass);
    set(32, "IsInstanceOf", &env_IsInstanceOf);
    set(33, "GetMethodID", &env_GetMethodID);
    for (int t = 0; t < 10; t++) {  // Object Boolean Byte Char Short Int Long Float Double Void
        set(34 + t * 3, "CallMethod", &call_handler<3, 2, ArgForm::Var>);
        set(35 + t * 3, "CallMethodV", &call_handler<3, 2, ArgForm::VaList>);
        set(36 + t * 3, "CallMethodA", &call_handler<3, 2, ArgForm::Array>);
        set(64 + t * 3, "CallNonvirtualMethod", &call_handler<4, 3, ArgForm::Var>);
        set(65 + t * 3, "CallNonvirtualMethodV", &call_handler<4, 3, ArgForm::VaList>);
        set(66 + t * 3, "CallNonvirtualMethodA", &call_handler<4, 3, ArgForm::Array>);
        set(114 + t * 3, "CallStaticMethod", &call_handler<3, 2, ArgForm::Var>);
        set(115 + t * 3, "CallStaticMethodV", &call_handler<3, 2, ArgForm::VaList>);
        set(116 + t * 3, "CallStaticMethodA", &call_handler<3, 2, ArgForm::Array>);
    }
    set(94, "GetFieldID", &env_GetFieldID);
    set(113, "GetStaticMethodID", &env_GetStaticMethodID);
    set(144, "GetStaticFieldID", &env_GetStaticFieldID);
    const char types[] = {'L', 'Z', 'B', 'C', 'S', 'I', 'J', 'F', 'D'};
    cpu::SvcFn getters[] = {&get_field_handler<'L'>, &get_field_handler<'Z'>, &get_field_handler<'B'>,
                            &get_field_handler<'C'>, &get_field_handler<'S'>, &get_field_handler<'I'>,
                            &get_field_handler<'J'>, &get_field_handler<'F'>, &get_field_handler<'D'>};
    cpu::SvcFn setters[] = {&set_field_handler<'L'>, &set_field_handler<'Z'>, &set_field_handler<'B'>,
                            &set_field_handler<'C'>, &set_field_handler<'S'>, &set_field_handler<'I'>,
                            &set_field_handler<'J'>, &set_field_handler<'F'>, &set_field_handler<'D'>};
    for (int t = 0; t < 9; t++) {
        (void)types;
        set(95 + t, "GetField", getters[t]);
        set(104 + t, "SetField", setters[t]);
        set(145 + t, "GetStaticField", getters[t]);
        set(154 + t, "SetStaticField", setters[t]);
    }
    set(163, "NewString", &env_NewString);
    set(164, "GetStringLength", &env_GetStringLength);
    set(165, "GetStringChars", &env_GetStringChars);
    set(166, "ReleaseStringChars", &env_Void);
    set(167, "NewStringUTF", &env_NewStringUTF);
    set(168, "GetStringUTFLength", &env_GetStringUTFLength);
    set(169, "GetStringUTFChars", &env_GetStringUTFChars);
    set(170, "ReleaseStringUTFChars", &env_Void);
    set(171, "GetArrayLength", &env_GetArrayLength);
    set(172, "NewObjectArray", &env_NewObjectArray);
    set(173, "GetObjectArrayElement", &env_GetObjectArrayElement);
    set(174, "SetObjectArrayElement", &env_SetObjectArrayElement);
    cpu::SvcFn newarr[] = {&new_parray_handler<'Z'>, &new_parray_handler<'B'>, &new_parray_handler<'C'>,
                           &new_parray_handler<'S'>, &new_parray_handler<'I'>, &new_parray_handler<'J'>,
                           &new_parray_handler<'F'>, &new_parray_handler<'D'>};
    for (int t = 0; t < 8; t++) {
        set(175 + t, "NewArray", newarr[t]);
        set(183 + t, "GetArrayElements", &env_GetArrayElements);
        set(191 + t, "ReleaseArrayElements", &env_Void);
        set(199 + t, "GetArrayRegion", &env_GetArrayRegion);
        set(207 + t, "SetArrayRegion", &env_SetArrayRegion);
    }
    set(215, "RegisterNatives", &env_RegisterNatives);
    set(216, "UnregisterNatives", &env_Zero);
    set(217, "MonitorEnter", &env_Zero);
    set(218, "MonitorExit", &env_Zero);
    set(219, "GetJavaVM", &env_GetJavaVM);
    set(220, "GetStringRegion", &env_GetStringRegion);
    set(221, "GetStringUTFRegion", &env_GetStringUTFRegion);
    set(222, "GetPrimitiveArrayCritical", &env_GetArrayElements);
    set(223, "ReleasePrimitiveArrayCritical", &env_Void);
    set(224, "GetStringCritical", &env_GetStringChars);
    set(225, "ReleaseStringCritical", &env_Void);
    set(226, "NewWeakGlobalRef", &env_Identity1);
    set(227, "DeleteWeakGlobalRef", &env_Void);
    set(228, "ExceptionCheck", &env_Zero);
    set(229, "NewDirectByteBuffer", &env_NewDirectByteBuffer);
    set(230, "GetDirectBufferAddress", &env_GetDirectBufferAddress);
    set(231, "GetDirectBufferCapacity", &env_GetDirectBufferCapacity);
    set(232, "GetObjectRefType", &env_GetObjectRefType);
    env_ptr = gaddr(env_table);
    g_env = gaddr(&env_ptr);

    vm_table[3] = stub("DestroyJavaVM", &vm_Zero);
    vm_table[4] = stub("AttachCurrentThread", &vm_Attach);
    vm_table[5] = stub("DetachCurrentThread", &vm_Zero);
    vm_table[6] = stub("GetEnv", &vm_GetEnv);
    vm_table[7] = stub("AttachCurrentThreadAsDaemon", &vm_Attach);
    vm_ptr = gaddr(vm_table);
    g_vm = gaddr(&vm_ptr);

    g_context = new_obj("org/metalbridge/host/PortActivity");
    g_player = new_obj("com/unity3d/player/UnityPlayerForActivityOrService");
    g_surface = new_obj("android/view/Surface");
    g_assets = new_obj("android/content/res/AssetManager");
    g_ui_looper = new_looper("UI thread");
    g_ui_looper_obj = looper_obj(g_ui_looper);
}

u64 vm() { return g_vm; }
u64 env() { return g_env; }
u64 new_object(const std::string& cls) { return new_obj(cls); }
u64 new_string(const std::string& s) { return new_str(s); }
std::string string_value(u64 h) { return str_of(h); }
u64 context() { return g_context; }
u64 unity_player() { return g_player; }
u64 surface() { return g_surface; }

u64 registered_native(const std::string& cls, const std::string& name) {
    std::lock_guard lk(g_mutex);
    auto it = g_natives.find(cls + "." + name);
    return it == g_natives.end() ? 0 : it->second;
}

void dump_registered_natives() {
    std::lock_guard lk(g_mutex);
    logf("[jni] %zu native methods registered\n", g_natives.size());
    for (auto& [k, v] : g_natives) ABR_TRACE("natives", "  %s -> %s\n", k.c_str(), cpu::describe_addr(v).c_str());
}

u64 motion_event(int action, int index, const Pointer* ptrs, int count, s64 t) {
    // Reuse a small ring of event objects to avoid unbounded growth.
    static int next = 0;
    std::lock_guard lk(g_motion_mutex);
    u64& h = g_motion_ring[next++ % 64];
    if (!h) h = new_obj("android/view/MotionEvent");
    g_motion[h] = Motion{action, index, std::vector<Pointer>(ptrs, ptrs + count), t};
    return h;
}

u64 key_event(int action, int keycode) {
    u64 h = new_obj("android/view/KeyEvent");
    obj(h)->fields["action"].i = static_cast<u64>(action);
    obj(h)->fields["keycode"].i = static_cast<u64>(keycode);
    return h;
}

void flush_prefs() {
    std::lock_guard lk(g_mutex);
    for (auto& [n, p] : g_prefs)
        if (p.loaded) save_prefs(n);
}

}  // namespace jni
}  // namespace abr
