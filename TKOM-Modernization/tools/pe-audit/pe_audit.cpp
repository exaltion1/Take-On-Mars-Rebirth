#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static uint16_t u16(const std::vector<uint8_t>& b, size_t p) {
    if (p > b.size() || b.size() - p < 2) throw std::runtime_error("truncated PE field");
    return static_cast<uint16_t>(b[p] | (uint16_t(b[p + 1]) << 8));
}
static uint32_t u32(const std::vector<uint8_t>& b, size_t p) {
    if (p > b.size() || b.size() - p < 4) throw std::runtime_error("truncated PE field");
    return uint32_t(b[p]) | (uint32_t(b[p + 1]) << 8) | (uint32_t(b[p + 2]) << 16) | (uint32_t(b[p + 3]) << 24);
}
static uint64_t u64(const std::vector<uint8_t>& b, size_t p) {
    return uint64_t(u32(b, p)) | (uint64_t(u32(b, p + 4)) << 32);
}
static std::string cstr(const std::vector<uint8_t>& b, size_t p) {
    if (p >= b.size()) throw std::runtime_error("string outside file");
    size_t e = p;
    while (e < b.size() && b[e]) ++e;
    if (e == b.size()) throw std::runtime_error("unterminated PE string");
    return std::string(reinterpret_cast<const char*>(b.data() + p), e - p);
}
struct Section { std::string name; uint32_t va, vsize, raw, rawsize, flags; };
struct Directory { uint32_t rva = 0, size = 0; };

static void inspect(const fs::path& path, bool all_exports) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open file");
    std::vector<uint8_t> b((std::istreambuf_iterator<char>(in)), {});
    if (b.size() < 64 || u16(b, 0) != 0x5a4d) throw std::runtime_error("missing DOS MZ header");
    const uint32_t pe = u32(b, 0x3c);
    if (u32(b, pe) != 0x00004550) throw std::runtime_error("missing PE signature");
    const uint16_t machine = u16(b, pe + 4), nsec = u16(b, pe + 6);
    const uint32_t timestamp = u32(b, pe + 8);
    const uint16_t optsize = u16(b, pe + 20), coff_flags = u16(b, pe + 22);
    const size_t opt = size_t(pe) + 24;
    const uint16_t magic = u16(b, opt);
    const uint8_t linker_major = b.at(opt + 2), linker_minor = b.at(opt + 3);
    const bool is64 = magic == 0x20b;
    if (!is64 && magic != 0x10b) throw std::runtime_error("unsupported optional-header format");
    const uint64_t imagebase = is64 ? u64(b, opt + 24) : u32(b, opt + 28);
    const uint32_t entry = u32(b, opt + 16);
    const uint16_t subsystem = u16(b, opt + 68);
    const uint32_t dirs_offset = is64 ? 112 : 96;
    const size_t dirbase = opt + dirs_offset;
    auto directory = [&](size_t i) -> Directory {
        const size_t p = dirbase + i * 8;
        if (p + 8 > opt + optsize) return {};
        return {u32(b, p), u32(b, p + 4)};
    };
    std::vector<Section> sections;
    const size_t sectab = opt + optsize;
    for (uint16_t i = 0; i < nsec; ++i) {
        const size_t p = sectab + size_t(i) * 40;
        if (p + 40 > b.size()) throw std::runtime_error("truncated section table");
        size_t n = 0; while (n < 8 && b[p + n]) ++n;
        sections.push_back({std::string(reinterpret_cast<const char*>(b.data() + p), n),
            u32(b,p+12),u32(b,p+8),u32(b,p+20),u32(b,p+16),u32(b,p+36)});
    }
    auto rva_offset = [&](uint32_t rva) -> std::optional<size_t> {
        for (const auto& s : sections) {
            const uint64_t span = std::max(s.vsize, s.rawsize);
            if (rva >= s.va && uint64_t(rva) < uint64_t(s.va) + span) {
                const uint64_t off = uint64_t(s.raw) + (rva - s.va);
                if (off < b.size()) return size_t(off);
            }
        }
        return std::nullopt;
    };
    const char* arch = machine == 0x14c ? "x86" : machine == 0x8664 ? "x64" : machine == 0xaa64 ? "ARM64" : "unknown";
    std::cout << "\n" << path.filename().string() << "\n"
              << "  size=" << b.size() << " machine=" << arch << " (0x" << std::hex << machine << ")"
              << " optional=" << (is64 ? "PE32+" : "PE32") << " linker=" << std::dec << unsigned(linker_major) << "." << unsigned(linker_minor)
              << " timestamp=" << timestamp << " imageBase=0x" << std::hex << imagebase
              << " entryRVA=0x" << entry << std::dec << " subsystem=" << subsystem
              << " LAA=" << ((coff_flags & 0x20) ? "yes" : "no") << "\n";
    for (const auto& s : sections)
        std::cout << "  section " << s.name << " RVA=0x" << std::hex << s.va << std::dec
                  << " virtual=" << s.vsize << " raw=" << s.rawsize << " flags=0x" << std::hex << s.flags << std::dec << "\n";

    auto imp = directory(1);
    if (imp.rva) {
        auto p = rva_offset(imp.rva);
        if (p) for (size_t i = 0; i < 4096 && *p + i * 20 + 20 <= b.size(); ++i) {
            size_t d = *p + i * 20;
            uint32_t original = u32(b,d), name = u32(b,d+12), thunk = u32(b,d+16);
            if (!original && !name && !thunk) break;
            auto no = rva_offset(name);
            if (no) std::cout << "  import " << cstr(b,*no) << "\n";
        }
    }
    auto exp = directory(0);
    if (exp.rva) {
        auto p = rva_offset(exp.rva);
        if (p && *p + 40 <= b.size()) {
            uint32_t nfunc = u32(b,*p+20), nnames = u32(b,*p+24), names = u32(b,*p+32);
            std::cout << "  exports functions=" << nfunc << " named=" << nnames << "\n";
            auto np = rva_offset(names);
            if (np) for (uint32_t i=0; i<nnames && (all_exports || i<40) && *np+size_t(i)*4+4<=b.size(); ++i) {
                auto so = rva_offset(u32(b,*np+size_t(i)*4));
                if (so) std::cout << "    " << cstr(b,*so) << "\n";
            }
            if (!all_exports && nnames > 40) std::cout << "    ... use --all-exports to list the remaining names\n";
        }
    }
}

int main(int argc, char** argv) {
    bool all_exports = false;
    for (int i=1; i<argc; ++i) if (std::string(argv[i]) == "--all-exports") all_exports = true;
    if (argc < 2) { std::cerr << "Usage: pe-audit [--all-exports] <file-or-directory> [more paths...]\n"; return 2; }
    int errors = 0;
    for (int i=1; i<argc; ++i) {
        if (std::string(argv[i]) == "--all-exports") continue;
        fs::path p = fs::u8path(argv[i]);
        try {
            if (fs::is_directory(p)) {
                for (const auto& e : fs::recursive_directory_iterator(p)) if (e.is_regular_file()) {
                    std::ifstream test(e.path(), std::ios::binary); char sig[2]{}; test.read(sig,2);
                    if (test.gcount()==2 && sig[0]=='M' && sig[1]=='Z') { try { inspect(e.path(), all_exports); } catch (const std::exception& ex) { ++errors; std::cerr << e.path().string() << ": " << ex.what() << "\n"; } }
                }
            } else inspect(p, all_exports);
        } catch (const std::exception& ex) { ++errors; std::cerr << p.string() << ": " << ex.what() << "\n"; }
    }
    return errors ? 1 : 0;
}
