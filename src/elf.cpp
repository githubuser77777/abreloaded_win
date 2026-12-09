#include "elf.h"

#include "memory.h"

#include <algorithm>
#include <cstdio>

namespace abr::elf {

namespace {

#pragma pack(push, 1)
struct Ehdr {
    u8 ident[16];
    u16 type, machine;
    u32 version;
    u64 entry, phoff, shoff;
    u32 flags;
    u16 ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct Phdr {
    u32 type, flags;
    u64 offset, vaddr, paddr, filesz, memsz, align;
};
struct Shdr {
    u32 name, type;
    u64 flags, addr, offset, size;
    u32 link, info;
    u64 addralign, entsize;
};
struct Dyn {
    s64 tag;
    u64 val;
};
struct Sym {
    u32 name;
    u8 info, other;
    u16 shndx;
    u64 value, size;
};
struct Rela {
    u64 offset, info;
    s64 addend;
};
#pragma pack(pop)

constexpr u32 PT_LOAD = 1, PT_DYNAMIC = 2, PT_PHDR = 6, PT_GNU_EH_FRAME = 0x6474e550;
constexpr u32 SHT_DYNSYM = 11;
constexpr s64 DT_NULL = 0, DT_NEEDED = 1, DT_PLTRELSZ = 2, DT_STRTAB = 5, DT_SYMTAB = 6, DT_RELA = 7,
              DT_RELASZ = 8, DT_STRSZ = 10, DT_INIT = 12, DT_JMPREL = 23, DT_INIT_ARRAY = 25,
              DT_FINI_ARRAY = 26, DT_INIT_ARRAYSZ = 27, DT_FINI_ARRAYSZ = 28, DT_GNU_HASH = 0x6ffffef5;
constexpr u32 R_AARCH64_ABS64 = 257, R_AARCH64_GLOB_DAT = 1025, R_AARCH64_JUMP_SLOT = 1026,
              R_AARCH64_RELATIVE = 1027;
constexpr u8 STB_WEAK = 2, STT_FUNC = 2, STT_GNU_IFUNC = 10;

bool read_file(const std::string& path, std::vector<u8>& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    _fseeki64(f, 0, SEEK_END);
    s64 n = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    out.resize(static_cast<size_t>(n));
    bool ok = std::fread(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    return ok;
}

u64 gnu_hash_nsyms(u64 gh) {
    const u32* h = gptr<u32>(gh);
    u32 nbuckets = h[0], symoffset = h[1], bloom_size = h[2];
    const u32* buckets = reinterpret_cast<const u32*>(gptr<u8>(gh) + 16 + bloom_size * 8ull);
    const u32* chain = buckets + nbuckets;
    u32 maxsym = 0;
    for (u32 i = 0; i < nbuckets; i++) maxsym = std::max(maxsym, buckets[i]);
    if (maxsym < symoffset) return symoffset;
    while (!(chain[maxsym - symoffset] & 1)) maxsym++;
    return maxsym + 1ull;
}

}  // namespace

bool load(Module& m, const std::string& path, std::string& err) {
    std::vector<u8> file;
    if (!read_file(path, file)) {
        err = "cannot read " + path;
        return false;
    }
    if (file.size() < sizeof(Ehdr)) {
        err = "truncated ELF";
        return false;
    }
    const Ehdr* eh = reinterpret_cast<const Ehdr*>(file.data());
    if (std::memcmp(eh->ident, "\x7f" "ELF", 4) != 0 || eh->ident[4] != 2 || eh->machine != 183) {
        err = "not an ELF64 AArch64 object";
        return false;
    }
    const Phdr* ph = reinterpret_cast<const Phdr*>(file.data() + eh->phoff);
    u64 lo = ~0ull, hi = 0;
    for (int i = 0; i < eh->phnum; i++) {
        if (ph[i].type != PT_LOAD) continue;
        lo = std::min(lo, ph[i].vaddr & ~0xfffull);
        hi = std::max(hi, (ph[i].vaddr + ph[i].memsz + 0xfff) & ~0xfffull);
    }
    if (lo != 0) {
        err = "unexpected non-zero first PT_LOAD";
        return false;
    }
    m.size = hi;
    m.base = mem::map_image(hi);
    if (m.base == mem::GMAP_FAILED || m.base == 0) {
        err = "cannot reserve image memory";
        return false;
    }
    m.path = path;
    m.name = path.substr(path.find_last_of("/\\") + 1);
    u64 dyn_addr = 0;
    for (int i = 0; i < eh->phnum; i++) {
        const Phdr& p = ph[i];
        if (p.type == PT_LOAD) {
            std::memcpy(gptr<void>(m.base + p.vaddr), file.data() + p.offset, p.filesz);
            if (p.flags & 1) {  // PF_X
                u64 a = m.base + p.vaddr, b = a + p.memsz;
                if (!m.text_lo || a < m.text_lo) m.text_lo = a;
                m.text_hi = std::max(m.text_hi, b);
            }
        } else if (p.type == PT_DYNAMIC) {
            dyn_addr = m.base + p.vaddr;
        } else if (p.type == PT_GNU_EH_FRAME) {
            m.eh_frame_hdr = m.base + p.vaddr;
        } else if (p.type == PT_PHDR) {
            m.phdr = m.base + p.vaddr;
        }
    }
    if (!m.phdr) m.phdr = m.base + eh->phoff;  // first PT_LOAD maps the headers
    m.phnum = eh->phnum;
    if (!dyn_addr) {
        err = "no PT_DYNAMIC";
        return false;
    }
    u64 gnu_hash = 0, init_array = 0, init_arraysz = 0, fini_array = 0, fini_arraysz = 0;
    std::vector<u64> needed_off;
    for (const Dyn* d = gptr<Dyn>(dyn_addr); d->tag != DT_NULL; d++) {
        switch (d->tag) {
        case DT_NEEDED: needed_off.push_back(d->val); break;
        case DT_STRTAB: m.strtab = m.base + d->val; break;
        case DT_SYMTAB: m.symtab = m.base + d->val; break;
        case DT_STRSZ: m.strsz = d->val; break;
        case DT_RELA: m.rela = m.base + d->val; break;
        case DT_RELASZ: m.relasz = d->val; break;
        case DT_JMPREL: m.jmprel = m.base + d->val; break;
        case DT_PLTRELSZ: m.pltrelsz = d->val; break;
        case DT_GNU_HASH: gnu_hash = m.base + d->val; break;
        case DT_INIT: m.init_fn = m.base + d->val; break;
        case DT_INIT_ARRAY: init_array = m.base + d->val; break;
        case DT_INIT_ARRAYSZ: init_arraysz = d->val; break;
        case DT_FINI_ARRAY: fini_array = m.base + d->val; break;
        case DT_FINI_ARRAYSZ: fini_arraysz = d->val; break;
        default: break;
        }
    }
    for (u64 off : needed_off) m.needed.emplace_back(gptr<char>(m.strtab + off));
    // Prefer section headers for the dynsym count; fall back to GNU hash.
    if (eh->shoff && eh->shnum && eh->shoff + eh->shnum * sizeof(Shdr) <= file.size()) {
        const Shdr* sh = reinterpret_cast<const Shdr*>(file.data() + eh->shoff);
        for (int i = 0; i < eh->shnum; i++)
            if (sh[i].type == SHT_DYNSYM && sh[i].entsize) m.nsyms = sh[i].size / sh[i].entsize;
    }
    if (!m.nsyms && gnu_hash) m.nsyms = gnu_hash_nsyms(gnu_hash);
    const Sym* syms = gptr<Sym>(m.symtab);
    for (u64 i = 1; i < m.nsyms; i++) {
        if (syms[i].shndx == 0 || syms[i].value == 0) continue;
        const char* nm = gptr<char>(m.strtab + syms[i].name);
        if (*nm) m.exports.emplace(nm, m.base + syms[i].value);
    }
    // init/fini arrays are read after relocation (entries are RELATIVE-relocated).
    m.init_array.assign(init_arraysz / 8, init_array);
    m.fini_array.assign(fini_arraysz / 8, fini_array);
    return true;
}

void relocate(Module& m, const Resolver& resolve) {
    const Sym* syms = gptr<Sym>(m.symtab);
    std::unordered_map<u32, u64> cache;
    auto sym_value = [&](u32 idx, bool& ok) -> u64 {
        ok = true;
        if (idx == 0) return 0;
        auto c = cache.find(idx);
        if (c != cache.end()) return c->second;
        const Sym& s = syms[idx];
        u64 v = 0;
        std::string name = gptr<char>(m.strtab + s.name);
        u8 type = s.info & 0xf;
        if (s.shndx != 0) {
            v = m.base + s.value;  // defined locally (symbolic binding)
            if (type == STT_GNU_IFUNC) fatal("%s: IFUNC %s unsupported", m.name.c_str(), name.c_str());
        } else {
            v = resolve(name, type == STT_FUNC || type == 0, (s.info >> 4) == STB_WEAK);
            if (!v && (s.info >> 4) != STB_WEAK) {
                m.unresolved.push_back(name);
                ok = false;
            }
        }
        cache[idx] = v;
        return v;
    };
    auto apply = [&](u64 table, u64 size) {
        const Rela* r = gptr<Rela>(table);
        for (u64 i = 0; i < size / sizeof(Rela); i++) {
            u64* where = gptr<u64>(m.base + r[i].offset);
            u32 type = static_cast<u32>(r[i].info);
            u32 sidx = static_cast<u32>(r[i].info >> 32);
            bool ok;
            switch (type) {
            case R_AARCH64_RELATIVE: *where = m.base + r[i].addend; break;
            case R_AARCH64_ABS64: *where = sym_value(sidx, ok) + r[i].addend; break;
            case R_AARCH64_GLOB_DAT:
            case R_AARCH64_JUMP_SLOT: *where = sym_value(sidx, ok) + r[i].addend; break;
            case 0: break;
            default: fatal("%s: unsupported relocation type %u", m.name.c_str(), type);
            }
        }
    };
    if (m.rela) apply(m.rela, m.relasz);
    if (m.jmprel) apply(m.jmprel, m.pltrelsz);
    std::sort(m.unresolved.begin(), m.unresolved.end());
    m.unresolved.erase(std::unique(m.unresolved.begin(), m.unresolved.end()), m.unresolved.end());
    for (auto& e : m.init_array) e = *gptr<u64>(e + 8 * (&e - m.init_array.data()));
    for (auto& e : m.fini_array) e = *gptr<u64>(e + 8 * (&e - m.fini_array.data()));
}

std::string describe(const Module& m, u64 addr) {
    const char* best = nullptr;
    u64 best_addr = 0;
    for (auto& [name, a] : m.exports) {
        if (a <= addr && a > best_addr) {
            best_addr = a;
            best = name.c_str();
        }
    }
    char buf[512];
    if (best)
        std::snprintf(buf, sizeof buf, "%s+0x%llx (%s+0x%llx)", m.name.c_str(),
                      (unsigned long long)(addr - m.base), best, (unsigned long long)(addr - best_addr));
    else
        std::snprintf(buf, sizeof buf, "%s+0x%llx", m.name.c_str(), (unsigned long long)(addr - m.base));
    return buf;
}

}  // namespace abr::elf
