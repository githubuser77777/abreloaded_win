// Minimal ELF64 AArch64 shared-object loader (guest VA == host VA).
#pragma once

#include "common.h"

#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace abr::elf {

struct Module {
    std::string name;
    std::string path;
    u64 base = 0;        // load bias: runtime address = base + link vaddr
    u64 size = 0;        // mapped span
    u64 text_lo = 0, text_hi = 0;  // executable range (runtime)
    u64 phdr = 0;        // runtime address of program headers
    u16 phnum = 0;
    u64 eh_frame_hdr = 0;
    std::vector<u64> init_array;
    std::vector<u64> fini_array;
    u64 init_fn = 0;
    std::unordered_map<std::string, u64> exports;  // defined dynamic symbols -> runtime address
    std::vector<std::string> needed;
    std::vector<std::string> unresolved;           // undefined, non-weak symbols with no provider

    // Raw dynamic info kept for relocation.
    u64 symtab = 0, strtab = 0, strsz = 0;
    u64 rela = 0, relasz = 0, jmprel = 0, pltrelsz = 0;
    u64 nsyms = 0;

    bool contains(u64 addr) const { return addr >= base && addr < base + size; }
    u64 lookup(const std::string& sym) const {
        auto it = exports.find(sym);
        return it == exports.end() ? 0 : it->second;
    }
};

// Load and map a module; does not relocate.
bool load(Module& m, const std::string& path, std::string& err);

// Resolver: returns runtime address for an undefined symbol or 0.
using Resolver = std::function<u64(const std::string& name, bool is_func, bool weak)>;
void relocate(Module& m, const Resolver& resolve);

// Nearest exported symbol at or below addr (for diagnostics).
std::string describe(const Module& m, u64 addr);

}  // namespace abr::elf
