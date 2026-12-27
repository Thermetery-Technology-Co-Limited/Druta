// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Import and header audit of Druta's Windows binaries. The loader refuses an
// image before any of its code runs when one imported function is missing from
// the DLL named for it, or when the header asks for a newer Windows.
//
//   check_imports --allowlist FILE [--quiet] PATH...
//       The XP policy of the MinGW core (tools/xp-imports.txt): only the listed
//       DLLs and functions, no delay imports, header versions up to the file's
//       limit. PATH is a binary or a directory of them (not recursive).
//   check_imports [--subsystem gui|console] [--legacy-x64-exports DIR] [--report FILE] BINARY
//       The desktop package's policy: system DLLs only, delay imports read like
//       normal ones, no static import of selected newer functions, headers up to
//       Windows 6.0. With the export maps of DIR, headers up to 5.2 and every
//       import present on x64 XP, Vista and Windows 7.
//
// Exit status: 0 clean, 1 violation, 2 usage or I/O error.
//
// The image is untrusted input. Every RVA is followed through the section table
// as the loader does, and the audit fails closed: whatever it cannot read, or
// reads as unusual (a bound import, an ordinal, a name outside printable
// ASCII), is a violation and never a skip. Descriptors are read up to an
// all-zero one, ignoring the directory's size field. The loader stops earlier,
// at the first descriptor whose Name or FirstThunk is zero; one that is not all
// zero is a violation here, so no later descriptor can hide behind it.
//
// Passing says that the import tables and header versions are within the
// policy. It does not prove that the image starts on that Windows.
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "core/sha256.h"
#include "json.hpp"

namespace {

namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;
using Version = std::array<unsigned, 2>;  // major, minor
using Names = std::set<std::string>;

constexpr std::uint64_t kMaxDescriptors = 4096, kMaxThunks = 65536, kMaxNameBytes = 512;
// Descriptors may share one thunk table, so a small file could otherwise
// describe hundreds of millions of imports.
constexpr std::size_t kMaxImports = 1 << 20;
constexpr std::uint32_t kImportDirectory = 1, kBoundImportDirectory = 11, kDelayImportDirectory = 13;

template <typename... Parts>
std::string concat(const Parts&... parts) {
    std::ostringstream out;
    (out << ... << parts);
    return out.str();
}
std::string hex(std::uint64_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
}
std::string text(const Version& version) { return concat(version[0], '.', version[1]); }
std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

// ---- the PE image ---------------------------------------------------------------------------

struct Malformed : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Import {
    bool delay;
    std::string dll;
    std::vector<std::string> functions;
};
struct Image {
    std::string machine;  // empty: unknown
    std::optional<Version> os_version, subsystem_version;
    std::optional<unsigned> subsystem;
    std::vector<Import> imports;        // one per descriptor
    std::vector<std::string> problems;  // violations found while reading
};

std::uint32_t u16(const std::uint8_t* at) { return std::uint32_t{at[0]} | std::uint32_t{at[1]} << 8; }
std::uint32_t u32(const std::uint8_t* at) { return u16(at) | u16(at + 2) << 16; }
std::uint64_t u64(const std::uint8_t* at) { return u32(at) | std::uint64_t{u32(at + 4)} << 32; }
Version version(const std::uint8_t* at) { return {u16(at), u16(at + 2)}; }

struct Section {
    std::uint64_t address, mapped;      // what the loader maps
    std::uint64_t raw_offset, backed;   // the part of it that comes from the file
};

class Reader {
public:
    Reader(const Bytes& data, Image& image) : data_(data), image_(image) {}
    void read(bool audit_delay_imports);

private:
    const std::uint8_t* file(std::uint64_t offset, std::uint64_t size) const {
        if (offset > data_.size() || size > data_.size() - offset)
            throw Malformed(concat("truncated: ", size, " bytes at file offset ", hex(offset), " run past the end (",
                                   hex(data_.size()), ")"));
        return data_.data() + offset;
    }
    // The section that holds `size` bytes at `rva` in its file data.
    const Section& section(std::uint64_t rva, std::uint64_t size, const std::string& what) const {
        for (const Section& one : sections_) {
            if (rva < one.address || rva >= one.address + one.mapped) continue;
            if (rva + size > one.address + one.backed)
                throw Malformed(concat(what, " at RVA ", hex(rva), " runs past the file data of its section"));
            return one;
        }
        throw Malformed(concat(what, " at RVA ", hex(rva), " maps to no section"));
    }
    const std::uint8_t* mapped(std::uint64_t rva, std::uint64_t size, const std::string& what) const {
        const Section& in = section(rva, size, what);
        return file(in.raw_offset + (rva - in.address), size);
    }
    std::string name(std::uint64_t rva, const std::string& what) const;
    void read_functions(Import& import, std::uint64_t thunks);
    void read_imports(std::uint64_t directory);
    void read_delay_imports(std::uint64_t directory);

    const Bytes& data_;
    Image& image_;
    std::vector<Section> sections_;
    bool wide_ = false;  // PE32+
    std::size_t import_count_ = 0;
};

std::string Reader::name(std::uint64_t rva, const std::string& what) const {
    const Section& in = section(rva, 1, what);
    const std::uint64_t at = rva - in.address, limit = std::min(in.backed - at, kMaxNameBytes);
    const std::uint8_t* first = file(in.raw_offset + at, limit);
    const std::uint8_t* last = std::find(first, first + limit, std::uint8_t{0});
    if (last == first + limit)
        throw Malformed(concat(what, " at RVA ", hex(rva), " is not terminated within ", kMaxNameBytes,
                               " bytes of its section"));
    if (first == last || std::any_of(first, last, [](std::uint8_t c) { return c < 0x21 || c > 0x7E; }))
        throw Malformed(concat(what, " at RVA ", hex(rva), " is not a plain printable ASCII name"));
    return {first, last};
}

void Reader::read_functions(Import& import, std::uint64_t thunks) {
    const std::string who = import.dll + (import.delay ? ": delay" : ":");
    const std::uint64_t size = wide_ ? 8 : 4;
    for (std::uint64_t slot = 0;; ++slot) {
        if (slot == kMaxThunks || ++import_count_ > kMaxImports) throw Malformed(who + " too many imports");
        const std::uint8_t* at = mapped(thunks + size * slot, size, concat(who, " thunk ", slot));
        const std::uint64_t value = wide_ ? u64(at) : u32(at);
        if (value == 0) break;
        if (value >> (8 * size - 1))
            image_.problems.push_back(concat(who, " import by ordinal ", value & 0xFFFF, ": not audited"));
        else if (value >> 31)
            throw Malformed(concat(who, " thunk ", slot, " value ", hex(value), " is neither an ordinal nor a name RVA"));
        else  // a two-byte hint precedes the name
            import.functions.push_back(name(value + 2, concat(who, " import name ", slot)));
    }
    if (import.functions.empty()) image_.problems.push_back(who + " no function imported by name");
}

void Reader::read_imports(std::uint64_t directory) {
    for (std::uint64_t number = 0; number < kMaxDescriptors; ++number) {
        const std::uint8_t* row = mapped(directory + 20 * number, 20, concat("import descriptor ", number));
        const std::uint32_t original = u32(row), stamp = u32(row + 4), forwarder = u32(row + 8), dll = u32(row + 12),
                            first = u32(row + 16);
        if (!(original || stamp || forwarder || dll || first)) {
            if (number == 0) throw Malformed("the import directory is empty (every binary imports kernel32)");
            return;
        }
        if (!dll || !first)
            throw Malformed(concat("import descriptor ", number, " is not all zero but has no ",
                                   dll ? "FirstThunk" : "name", ": the loader stops here, the audit cannot"));
        Import import{false, name(dll, concat("DLL name of import descriptor ", number)), {}};
        if (stamp || forwarder)
            image_.problems.push_back(concat(import.dll, ": bound import descriptor (TimeDateStamp ", hex(stamp),
                                             ", ForwarderChain ", hex(forwarder), "): not audited"));
        read_functions(image_.imports.emplace_back(std::move(import)), original ? original : first);
    }
    throw Malformed(concat("more than ", kMaxDescriptors, " import descriptors"));
}

void Reader::read_delay_imports(std::uint64_t directory) {
    if (!directory) throw Malformed("delay-import directory has size but no RVA");
    for (std::uint64_t number = 0; number < kMaxDescriptors; ++number) {
        const std::string what = concat("delay-import descriptor ", number);
        const std::uint8_t* row = mapped(directory + 32 * number, 32, what);
        if (std::all_of(row, row + 32, [](std::uint8_t byte) { return byte == 0; })) {
            if (number == 0) throw Malformed("delay-import directory is empty");
            return;
        }
        const std::uint32_t attributes = u32(row), dll = u32(row + 4), module = u32(row + 8), addresses = u32(row + 12),
                            names = u32(row + 16), bound = u32(row + 20), stamp = u32(row + 28);
        if (attributes != 1) throw Malformed("delay imports must use understood RVA-based descriptors (attributes=1)");
        // The module handle may lie in zero-filled memory; only the name table must come from the file.
        if (!dll || !module || !addresses || !names)
            throw Malformed(what + " lacks a required name/handle/thunk RVA");
        Import import{true, name(dll, "DLL name of " + what), {}};
        if (bound || stamp) image_.problems.push_back(import.dll + ": bound delay import descriptor: not audited");
        read_functions(image_.imports.emplace_back(std::move(import)), names);
    }
    throw Malformed(concat("more than ", kMaxDescriptors, " delay-import descriptors"));
}

void Reader::read(bool audit_delay_imports) {
    if (data_.size() < 2 || data_[0] != 'M' || data_[1] != 'Z') throw Malformed("not a PE image (no MZ header)");
    const std::uint64_t header = u32(file(0x3C, 4));
    if (std::memcmp(file(header, 4), "PE\0\0", 4) != 0) throw Malformed("not a PE image (no PE signature)");
    const std::uint8_t* coff = file(header + 4, 20);
    const std::uint32_t machine = u16(coff), section_count = u16(coff + 2), optional_size = u16(coff + 16);
    if (machine != 0x014C && machine != 0x8664)
        throw Malformed(concat("machine ", hex(machine), " is neither i386 nor x86-64"));
    wide_ = machine == 0x8664;
    image_.machine = wide_ ? "x86_64" : "i686";

    const std::uint64_t optional = header + 24;
    const std::uint32_t magic = u16(file(optional, 2));
    if (magic != (wide_ ? 0x20Bu : 0x10Bu))
        throw Malformed(concat("optional header magic ", hex(magic), " does not match machine ", image_.machine));
    const Version os = version(file(optional + 40, 4)), subsystem = version(file(optional + 48, 4));
    image_.os_version = os;
    image_.subsystem_version = subsystem;
    const std::uint64_t count_at = optional + (wide_ ? 108 : 92);
    const std::uint32_t count = u32(file(count_at, 4));
    if (count > 16 || count_at + 4 + 8 * count > optional + optional_size)
        throw Malformed(concat(count, " data directories do not fit the optional header (", optional_size, " bytes)"));
    const std::uint8_t* directories = file(count_at + 4, 8 * count);
    const auto directory = [&](std::uint32_t index) {
        return index < count ? std::pair{u32(directories + 8 * index), u32(directories + 8 * index + 4)}
                             : std::pair{0u, 0u};
    };

    for (std::uint32_t index = 0; index < section_count; ++index) {
        const std::uint8_t* row = file(optional + optional_size + 40 * std::uint64_t{index}, 24);
        const std::uint32_t virtual_size = u32(row + 8), address = u32(row + 12), raw_size = u32(row + 16),
                            raw_offset = u32(row + 20);
        if (raw_size && std::uint64_t{raw_offset} + raw_size > data_.size())
            throw Malformed(concat("section ", index, " runs past the end of the file"));
        const std::uint32_t mapped_size = virtual_size ? virtual_size : raw_size;
        sections_.push_back({address, mapped_size, raw_offset, std::min(mapped_size, raw_size)});
    }

    const auto [imports, imports_size] = directory(kImportDirectory);
    const auto [bound, bound_size] = directory(kBoundImportDirectory);
    const auto [delay, delay_size] = directory(kDelayImportDirectory);
    if (bound || bound_size) image_.problems.push_back("bound-import directory present: not audited");
    if ((delay || delay_size) && !audit_delay_imports)
        image_.problems.push_back("delay-import directory present: not audited");
    if (!imports) throw Malformed("no import directory (every binary imports kernel32)");
    read_imports(imports);
    image_.subsystem = u16(file(optional + 68, 2));
    if ((delay || delay_size) && audit_delay_imports) read_delay_imports(delay);
}

Image read_image(const Bytes& data, bool audit_delay_imports) {
    Image image;
    try {
        Reader(data, image).read(audit_delay_imports);
    } catch (const Malformed& error) {
        image.problems.push_back(error.what());
    }
    return image;
}

Bytes read_file(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    Bytes data{std::istreambuf_iterator<char>(file), {}};
    if (!file) throw std::runtime_error(path.string() + ": cannot be read");
    return data;
}
std::vector<std::string> read_lines(const fs::path& path) {
    const Bytes data = read_file(path);
    std::istringstream in({data.begin(), data.end()});
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

// ---- the core's XP policy -------------------------------------------------------------------

struct Allowlist {
    // DLL in lower case -> machine, or empty for both -> functions
    std::map<std::string, std::map<std::string, Names>> functions;
    std::map<std::string, Version> limits;  // machine -> highest header version

    bool allows(const std::string& dll, const std::string& machine, const std::string& function) const {
        const auto& sets = functions.at(dll);
        return std::any_of(sets.begin(), sets.end(), [&](const auto& set) {
            return (set.first.empty() || set.first == machine) && set.second.count(function);
        });
    }
};

// Sections: [DLL], [DLL machine] and [header-version-limit]; # starts a comment.
Allowlist read_allowlist(const fs::path& path) {
    static const std::regex section(R"(\[\s*(\S+?)(?:\s+(i686|x86_64))?\s*\])");
    static const std::regex limit(R"((i686|x86_64)\s+(\d{1,5})\.(\d{1,5}))");
    static const std::regex padding(R"(#.*|^\s+)");
    static const std::regex function("[A-Za-z_][A-Za-z0-9_@]*");
    static const std::string limits = "header-version-limit";
    Allowlist allow;
    std::string dll;
    Names* names = nullptr;
    std::size_t number = 0;
    for (std::string line : read_lines(path)) {
        ++number;
        line = std::regex_replace(line, padding, "");
        while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.pop_back();
        if (line.empty()) continue;
        std::smatch match;
        if (std::regex_match(line, match, section)) {
            dll = lower(match[1]);
            if (dll != limits) {
                names = &allow.functions[dll][match[2]];
                continue;
            }
            if (!match[2].matched) continue;
        } else if (dll == limits) {
            if (std::regex_match(line, match, limit) &&
                allow.limits.emplace(match[1], Version{static_cast<unsigned>(std::stoul(match[2])),
                                                       static_cast<unsigned>(std::stoul(match[3]))}).second)
                continue;
        } else if (!dll.empty() && std::regex_match(line, function)) {
            names->insert(line);
            continue;
        }
        throw std::runtime_error(concat(path.filename().string(), " line ", number, ": \"", line,
                                        "\" is not a section, one version limit per machine, or a function name"));
    }
    if (allow.limits.size() != 2)
        throw std::runtime_error(path.filename().string() + ": [header-version-limit] must cover i686 and x86_64");
    return allow;
}

std::vector<std::string> audit_core(const Image& image, const Allowlist& allow) {
    std::vector<std::string> violations = image.problems;
    if (image.machine.empty()) return violations;
    const Version limit = allow.limits.at(image.machine);
    for (const auto& [label, version] : {std::pair{"operating system", image.os_version},
                                         std::pair{"subsystem", image.subsystem_version}})
        if (version && *version > limit)
            violations.push_back(concat(label, " version ", text(*version), " is above ", text(limit),
                                        ", the limit for ", image.machine));
    for (const Import& import : image.imports) {
        const std::string dll = lower(import.dll);
        if (!allow.functions.count(dll)) {
            violations.push_back("DLL not allowed: " + import.dll);
            continue;
        }
        for (const std::string& function : import.functions)
            if (!allow.allows(dll, image.machine, function))
                violations.push_back(concat(import.dll, '!', function, " is not in the allowlist for ", image.machine));
    }
    return violations;
}

int check_core(const fs::path& allowlist, const std::vector<fs::path>& paths, bool quiet) {
    const Allowlist allow = read_allowlist(allowlist);
    std::vector<fs::path> binaries;
    for (const fs::path& path : paths) {
        if (!fs::is_directory(path)) {
            binaries.push_back(path);
            continue;
        }
        const auto first = static_cast<std::ptrdiff_t>(binaries.size());
        for (const auto& entry : fs::directory_iterator(path)) {
            const std::string extension = lower(entry.path().extension().string());
            if (extension == ".dll" || extension == ".exe") binaries.push_back(entry.path());
        }
        std::sort(binaries.begin() + first, binaries.end());
    }
    if (binaries.empty()) throw std::runtime_error("no .dll or .exe found");
    std::size_t clean = 0;
    for (const fs::path& path : binaries) {
        const Image image = read_image(read_file(path), false);
        const std::vector<std::string> violations = audit_core(image, allow);
        std::string about = image.machine.empty() ? "unknown machine" : image.machine;
        if (image.os_version)
            about += ", OS " + text(*image.os_version) + ", subsystem " + text(*image.subsystem_version);
        std::printf("%s (%s):\n", path.string().c_str(), about.c_str());
        for (const Import& import : image.imports) {
            std::printf("  %s: %zu functions\n", import.dll.c_str(), import.functions.size());
            if (quiet) continue;
            for (const std::string& function : import.functions) std::printf("    %s\n", function.c_str());
        }
        for (const std::string& violation : violations) std::printf("  VIOLATION: %s\n", violation.c_str());
        std::printf("  %s\n", violations.empty() ? "ok" : "FAIL");
        clean += violations.empty();
    }
    std::printf("check_imports: %zu of %zu binaries clean (every import and the header versions judged against %s)\n",
                clean, binaries.size(), allowlist.filename().string().c_str());
    return clean == binaries.size() ? 0 : 1;
}

// ---- the desktop package's policy ------------------------------------------------------------

const Names kSystemDlls{"kernel32.dll", "user32.dll", "gdi32.dll",    "d3d9.dll",     "dwmapi.dll",
                        "imm32.dll",    "shell32.dll", "comdlg32.dll", "advapi32.dll", "msvcrt.dll"};

// Functions that must be looked up at run time, because older supported systems
// do not have them. Not a complete list of every newer Windows function.
const Names kNewerFunctions{
    "AdjustWindowRectExForDpi", "AreDpiAwarenessContextsEqual", "EnableNonClientDpiScaling",
    "GetAwarenessFromDpiAwarenessContext", "GetDpiForSystem", "GetDpiForWindow", "GetSystemMetricsForDpi",
    "GetThreadDpiAwarenessContext", "GetWindowDpiAwarenessContext", "IsValidDpiAwarenessContext",
    "SetProcessDpiAwarenessContext", "SetThreadDpiAwarenessContext", "LogicalToPhysicalPointForPerMonitorDPI",
    "PhysicalToLogicalPointForPerMonitorDPI", "GetSystemTimePreciseAsFileTime", "GetThreadDescription",
    "SetThreadDescription", "WaitOnAddress", "WakeByAddressAll", "WakeByAddressSingle"};

// x64 XP / Server 2003, Vista and Windows 7: the export maps of YY-Thunks.
constexpr const char* kLegacyBuilds[] = {"5.2.3790", "6.0.6000", "6.1.7600"};

struct ExportMap {
    std::string build;
    std::map<std::string, Names> exports;  // DLL in lower case -> functions
};

std::vector<ExportMap> read_legacy_exports(const fs::path& directory) {
    const auto decimal = [](const std::string& value) {
        return !value.empty() && value.find_first_not_of("0123456789") == std::string::npos;
    };
    std::vector<ExportMap> maps;
    for (const std::string build : kLegacyBuilds) {
        ExportMap map{build, {}};
        Names* names = nullptr;
        std::vector<std::string> lines = read_lines(directory / (build + ".txt"));
        if (!lines.empty() && lines[0].compare(0, 3, "\xef\xbb\xbf") == 0) lines[0].erase(0, 3);
        for (const std::string& line : lines) {
            if (line.empty()) continue;
            if (line.front() == '[' && line.back() == ']') {
                names = &map.exports[lower(line.substr(1, line.size() - 2))];
                continue;
            }
            const std::size_t equals = line.find('=');
            if (!names || !decimal(line.substr(0, equals)))
                throw std::runtime_error(concat("invalid export inventory ", build, ".txt: \"", line, '"'));
            // An export with only an ordinal cannot satisfy an import by name.
            if (equals != std::string::npos) names->insert(line.substr(equals + 1));
        }
        if (!map.exports.count("kernel32.dll"))
            throw std::runtime_error(concat("missing kernel32.dll in ", build, ".txt"));
        maps.push_back(std::move(map));
    }
    return maps;
}

// Without `legacy`, the policy of the normal desktop build.
std::vector<std::string> audit_desktop(const Image& image, bool console, const std::vector<ExportMap>* legacy) {
    std::vector<std::string> violations = image.problems;
    if (legacy && image.machine != "x86_64")
        violations.push_back("the legacy desktop package requires an x86_64 PE");
    const Version limit = legacy ? Version{5, 2} : Version{6, 0};
    for (const auto& [label, version] : {std::pair{"operating system", image.os_version},
                                         std::pair{"subsystem", image.subsystem_version}})
        if (version && *version > limit)
            violations.push_back(concat(label, " header ", text(*version), " exceeds Windows ", text(limit)));
    const unsigned expected = console ? 3 : 2;
    if (image.subsystem && *image.subsystem != expected)
        violations.push_back(concat("PE subsystem ", *image.subsystem, " is not Windows ", console ? "console" : "GUI",
                                    " (", expected, ")"));
    for (const Import& import : image.imports) {
        const std::string dll = lower(import.dll);
        // The compatibility object of the legacy package uses the system COM allocator.
        if (!kSystemDlls.count(dll) && !(legacy && dll == "ole32.dll"))
            violations.push_back(concat("unexpected dependency: ", import.dll, " (",
                                        import.delay ? "delay" : "normal", " import)"));
        if (legacy) {
            const Names wanted(import.functions.begin(), import.functions.end());
            for (const ExportMap& map : *legacy) {
                const auto exports = map.exports.find(dll);
                for (const std::string& function : wanted)
                    if (exports == map.exports.end() || !exports->second.count(function))
                        violations.push_back(
                            concat(import.dll, '!', function, " is absent from x64 Windows ", map.build));
            }
        }
        for (const std::string& function : import.functions)
            if (kNewerFunctions.count(function))
                violations.push_back(concat("newer API must be dynamically resolved: ", import.dll, '!', function));
    }
    Names seen;  // several descriptors may name one DLL
    violations.erase(std::remove_if(violations.begin(), violations.end(),
                                    [&](const std::string& one) { return !seen.insert(one).second; }),
                     violations.end());
    return violations;
}

int check_desktop(const fs::path& path, bool console, const fs::path& legacy_exports, const fs::path& report_path) {
    using Json = nlohmann::ordered_json;
    std::vector<ExportMap> maps;
    const bool legacy = !legacy_exports.empty();
    if (legacy) maps = read_legacy_exports(legacy_exports);
    const Bytes data = read_file(path);
    const Image image = read_image(data, true);
    const std::vector<std::string> violations = audit_desktop(image, console, legacy ? &maps : nullptr);
    const std::string limitation =
        legacy ? "All named imports checked against the YY-Thunks x64 XP/Server 2003, Vista and Windows 7 export "
                 "inventories. Startup, rendering and NVIDIA driver capabilities require real OS tests."
               : "Passing audits PE headers, dependency DLLs and selected newer static APIs only. The system-function "
                 "API floor audit is incomplete. This is not proof of Vista/7 launch, static CRT compatibility, fonts, "
                 "device reset or rendering.";

    if (!report_path.empty()) {
        const auto optional = [](const auto& value) { return value ? Json(*value) : Json(); };
        Json imports = Json::array(), builds = Json::array();
        for (const Import& import : image.imports)
            imports.push_back({{"kind", import.delay ? "delay" : "normal"},
                               {"dll", import.dll},
                               {"functions", import.functions}});
        for (const ExportMap& map : maps) builds.push_back(map.build);
        const Json report{{"format", 1},
                          {"sha256", druta::sha256_hex(data.data(), data.size())},
                          {"machine", image.machine.empty() ? Json() : Json(image.machine)},
                          {"os_version", optional(image.os_version)},
                          {"subsystem_version", optional(image.subsystem_version)},
                          {"subsystem", optional(image.subsystem)},
                          {"imports", imports},
                          {"passed", violations.empty()},
                          {"violations", violations},
                          {"legacy_x64_exports", builds},
                          {"limitation", limitation},
                          {"executable", (legacy ? path.filename() : fs::weakly_canonical(path)).u8string()}};
        if (report_path.has_parent_path()) fs::create_directories(report_path.parent_path());
        std::ofstream out(report_path);
        out << report.dump(2, ' ', true) << '\n';
        if (!out.flush()) throw std::runtime_error(report_path.string() + ": cannot be written");
    }
    std::printf("%s: %s\n", violations.empty() ? "PASS" : "FAIL", path.string().c_str());
    for (const Import& import : image.imports)
        std::printf("  %s: %s (%zu functions)\n", import.delay ? "delay" : "normal", import.dll.c_str(),
                    import.functions.size());
    for (const std::string& violation : violations) std::printf("  VIOLATION: %s\n", violation.c_str());
    std::printf("%s\n", limitation.c_str());
    return violations.empty() ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) try {
    std::map<std::string, std::string> options{
        {"--allowlist", ""}, {"--subsystem", ""}, {"--legacy-x64-exports", ""}, {"--report", ""}};
    std::vector<fs::path> paths;
    bool quiet = false, understood = true;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--quiet") quiet = true;
        else if (options.count(argument) && i + 1 < argc) options[argument] = argv[++i];
        else if (argument.compare(0, 2, "--") == 0) understood = false;
        else paths.emplace_back(argument);
    }
    const std::string allowlist = options["--allowlist"], subsystem = options["--subsystem"],
                      legacy = options["--legacy-x64-exports"], report = options["--report"];
    if (understood && !allowlist.empty() && !paths.empty() && (subsystem + legacy + report).empty())
        return check_core(allowlist, paths, quiet);
    if (understood && allowlist.empty() && !quiet && paths.size() == 1 &&
        (subsystem.empty() || subsystem == "gui" || subsystem == "console"))
        return check_desktop(paths[0], subsystem == "console", legacy, report);
    throw std::runtime_error(
        "usage: check_imports --allowlist FILE [--quiet] PATH...\n"
        "       check_imports [--subsystem gui|console] [--legacy-x64-exports DIR] [--report FILE] BINARY");
} catch (const std::exception& error) {
    std::fprintf(stderr, "check_imports: %s\n", error.what());
    return 2;
}
