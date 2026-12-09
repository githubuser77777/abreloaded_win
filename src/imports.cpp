#include "bionic.h"

#include <mutex>
#include <set>
#include <unordered_map>

namespace abr {

void set_errno(int e) { cpu::self()->guest_errno = e; }
int get_errno() { return cpu::self()->guest_errno; }

namespace imports {

namespace {
std::mutex g_mutex;
std::unordered_map<std::string, u64>& table() {
    static std::unordered_map<std::string, u64> t;
    return t;
}

void missing_handler(cpu::Regs& r, void* user) {
    const char* name = static_cast<const char*>(user);
    static std::mutex m;
    static std::set<std::string> seen;
    {
        std::lock_guard lk(m);
        if (seen.insert(name).second || trace_enabled("missing"))
            logf("[missing] unimplemented import %s called from %s (x0=%llx x1=%llx)\n", name,
                 cpu::describe_addr(r.lr()).c_str(), (unsigned long long)r.x(0), (unsigned long long)r.x(1));
    }
    r.set_x(0, 0);
}
}  // namespace

void add(const char* name, cpu::SvcFn fn, void* user) {
    u32 id = cpu::register_svc(name, fn, user);
    std::lock_guard lk(g_mutex);
    table()[name] = cpu::svc_stub(id);
}

void add_data(const char* name, u64 addr) {
    std::lock_guard lk(g_mutex);
    table()[name] = addr;
}

u64 resolve(const std::string& name) {
    std::lock_guard lk(g_mutex);
    auto it = table().find(name);
    return it == table().end() ? 0 : it->second;
}

bool known(const std::string& name) { return resolve(name) != 0; }

u64 resolve_or_stub(const std::string& name) {
    if (u64 a = resolve(name)) return a;
    char* copy = _strdup(name.c_str());
    u32 id = cpu::register_svc(copy, &missing_handler, copy);
    u64 stub = cpu::svc_stub(id);
    std::lock_guard lk(g_mutex);
    table()[name] = stub;
    return stub;
}

void register_all() {
    register_libc_string();
    register_libc_math();
    register_libc_stdio();
    register_libc_fs();
    register_libc_thread();
    register_libc_misc();
    register_android();
    register_egl_gles();
    register_vulkan();
    register_audio();
    register_media();
}

}  // namespace imports
}  // namespace abr
