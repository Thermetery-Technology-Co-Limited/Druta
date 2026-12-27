// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// tools/check_imports.cpp on small PE images built here: every rule fails on
// its cause and passes once the cause is removed, and damaged images are
// refused without a crash.
#include "test.h"

#include <functional>
#include <random>

#define main check_imports_main
#include "../tools/check_imports.cpp"
#undef main

namespace {

constexpr std::uint32_t kIdata = 0x1000, kOther = 0x3000, kFileAlign = 0x200;
constexpr std::uint64_t kOrdinal32 = 1ull << 31, kOrdinal64 = 1ull << 63;

void put(Bytes& bytes, std::size_t at, std::uint64_t value, std::size_t size) {
    if (bytes.size() < at + size) bytes.resize(at + size);
    for (std::size_t i = 0; i < size; ++i) bytes[at + i] = static_cast<std::uint8_t>(value >> (8 * i));
}

// One section's bytes; add() appends and returns the RVA of what it appended.
struct Area {
    std::uint32_t rva;
    Bytes bytes{};
    std::uint32_t add(const std::string& data, std::size_t align = 2) {
        bytes.resize((bytes.size() + align - 1) / align * align);
        const auto at = static_cast<std::uint32_t>(rva + bytes.size());
        bytes.insert(bytes.end(), data.begin(), data.end());
        return at;
    }
};

// An import descriptor. thunks are extra raw lookup values after the functions.
struct Dll {
    std::string name;
    std::vector<std::string> functions;
    std::vector<std::uint64_t> thunks{};
    bool name_in_other = false, functions_in_other = false, original_thunk = true;
    std::uint32_t stamp = 0, forwarder = 0, name_rva = 0, first_thunk = 0;  // the RVAs override the built ones
};
struct Row {
    std::uint32_t original, stamp, forwarder, name, first;
};

// Headers, .idata at 0x1000 with the import directory, and .other at 0x3000.
struct Pe {
    bool wide = false;
    std::vector<Dll> imports{{"KERNEL32.dll", {"GetProcAddress", "Sleep"}}, {"msvcrt.dll", {"malloc"}}};
    Version os{5, 1}, subsystem_version{5, 1};
    std::uint32_t subsystem = 2, machine = 0, magic = 0, directory_count = 16;
    std::map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> directories{};
    std::vector<Row> last_rows{{0, 0, 0, 0, 0}};
    std::string other{};                    // at the start of .other
    std::uint32_t other_virtual_extra = 0;  // .other is this much larger in memory than in the file

    std::string thunk(std::uint64_t value) const {
        std::string out;
        for (unsigned i = 0; i < (wide ? 8u : 4u); ++i) out += static_cast<char>(value >> (8 * i));
        return out;
    }
    // One delay-import descriptor for a single function, placed in .other.
    Pe& delay(const std::string& dll, const std::string& function, std::uint32_t attributes = 1) {
        Area area{kOther};
        area.add(std::string(64, '\0'));
        const std::uint32_t name = area.add(dll + '\0'), hint = area.add(std::string(2, '\0') + function + '\0'),
                            module = area.add(thunk(0), 8), names = area.add(thunk(hint) + thunk(0), 8),
                            addresses = area.add(thunk(hint) + thunk(0), 8);
        const std::uint32_t row[] = {attributes, name, module, addresses, names};
        for (std::size_t i = 0; i < std::size(row); ++i) put(area.bytes, 4 * i, row[i], 4);
        other.assign(area.bytes.begin(), area.bytes.end());
        directories[kDelayImportDirectory] = {kOther, 64};
        return *this;
    }
    Bytes build() const;
};

Bytes Pe::build() const {
    Area idata{kIdata}, extra{kOther};
    extra.add(other);
    const std::size_t row_count = imports.size() + last_rows.size();
    idata.add(std::string(20 * row_count, '\0'));
    std::vector<Row> rows;
    for (const Dll& dll : imports) {
        const std::uint32_t name = (dll.name_in_other ? extra : idata).add(dll.name + '\0');
        std::string table;
        Area& functions = dll.functions_in_other ? extra : idata;
        for (const std::string& function : dll.functions)
            table += thunk(functions.add(std::string(2, '\0') + function + '\0'));
        for (const std::uint64_t value : dll.thunks) table += thunk(value);
        table += thunk(0);
        const std::uint32_t lookup = functions.add(table, 8), first = idata.add(table, 8);
        rows.push_back({dll.original_thunk ? lookup : 0, dll.stamp, dll.forwarder, dll.name_rva ? dll.name_rva : name,
                        dll.first_thunk ? dll.first_thunk : first});
    }
    rows.insert(rows.end(), last_rows.begin(), last_rows.end());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const std::uint32_t words[] = {rows[i].original, rows[i].stamp, rows[i].forwarder, rows[i].name, rows[i].first};
        for (std::size_t j = 0; j < 5; ++j) put(idata.bytes, 20 * i + 4 * j, words[j], 4);
    }

    Bytes image(kFileAlign);
    const std::uint32_t optional = 0x58, optional_size = (wide ? 112 : 96) + 8 * directory_count,
                        count_at = optional + (wide ? 108 : 92);
    put(image, 0, 'M' | 'Z' << 8, 2);
    put(image, 0x3C, 0x40, 4);
    put(image, 0x40, 'P' | 'E' << 8, 4);
    put(image, 0x44, machine ? machine : wide ? 0x8664 : 0x014C, 2);
    put(image, 0x46, 2, 2);
    put(image, 0x54, optional_size, 2);
    put(image, optional, magic ? magic : wide ? 0x20B : 0x10B, 2);
    for (std::size_t i = 0; i < 2; ++i) {
        put(image, optional + 40 + 2 * i, os[i], 2);
        put(image, optional + 48 + 2 * i, subsystem_version[i], 2);
    }
    put(image, optional + 68, subsystem, 2);
    put(image, count_at, directory_count, 4);
    auto all = directories;
    all.try_emplace(kImportDirectory, kIdata, static_cast<std::uint32_t>(20 * row_count));
    for (const auto& [index, value] : all) {
        if (index >= directory_count) continue;
        put(image, count_at + 4 + 8 * index, value.first, 4);
        put(image, count_at + 8 + 8 * index, value.second, 4);
    }
    std::size_t header = optional + optional_size;
    for (const Area* area : {&idata, &extra}) {
        const std::size_t size = std::max<std::size_t>(area->bytes.size(), 1), offset = image.size();
        const std::size_t aligned = (size + kFileAlign - 1) / kFileAlign * kFileAlign;
        const bool larger = area == &extra && other_virtual_extra;
        put(image, header + 8, size + (larger ? other_virtual_extra : 0), 4);
        put(image, header + 12, area->rva, 4);
        put(image, header + 16, larger ? area->bytes.size() : aligned, 4);
        put(image, header + 20, offset, 4);
        header += 40;
        image.resize(offset + aligned);
        std::copy(area->bytes.begin(), area->bytes.end(), image.begin() + static_cast<std::ptrdiff_t>(offset));
    }
    return image;
}

Pe pe(std::vector<Dll> imports, bool wide = false) {
    Pe out;
    out.imports = std::move(imports);
    out.wide = wide;
    return out;
}
Pe desktop(bool wide = true) {
    Pe out = pe({{"KERNEL32.dll", {"GetProcAddress", "Sleep"}}, {"D3D9.dll", {"Direct3DCreate9"}}}, wide);
    out.os = out.subsystem_version = {6, 0};
    return out;
}

const Allowlist& shipped_allowlist() {
    static const Allowlist allow = read_allowlist(DRUTA_NATIVE_DIR "/tools/xp-imports.txt");
    return allow;
}
std::vector<std::string> core(const Bytes& data) { return audit_core(read_image(data, false), shipped_allowlist()); }
std::vector<std::string> ui(const Bytes& data, bool console = false, const std::vector<ExportMap>* legacy = nullptr) {
    return audit_desktop(read_image(data, true), console, legacy);
}
std::string joined(const std::vector<std::string>& lines) {
    std::string out;
    for (const std::string& line : lines) out += line + '\n';
    return out;
}
bool mentions(const std::vector<std::string>& lines, const std::string& what) {
    return joined(lines).find(what) != std::string::npos;
}

struct Folder {
    fs::path path = fs::temp_directory_path() / ("druta-check-imports-" + std::to_string(std::random_device{}()));
    Folder() { fs::create_directories(path); }
    ~Folder() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    std::string write(const std::string& name, const Bytes& data) const {
        std::ofstream(path / name, std::ios::binary)
            .write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        return (path / name).string();
    }
    std::string write(const std::string& name, const std::string& data) const {
        return write(name, Bytes(data.begin(), data.end()));
    }
};
int run(std::vector<std::string> arguments) {
    arguments.insert(arguments.begin(), "check_imports");
    std::vector<char*> argv;
    for (std::string& one : arguments) argv.push_back(one.data());
    return check_imports_main(static_cast<int>(argv.size()), argv.data());
}

}  // namespace

TEST(imports_core_policy_accepts_clean_images) {
    for (const bool wide : {false, true}) {
        Pe image;
        image.wide = wide;
        image.os = image.subsystem_version = {5, wide ? 2u : 1u};
        CHECK_EQ(joined(core(image.build())), "");
        const Image read = read_image(image.build(), false);
        CHECK_EQ(read.machine, wide ? "x86_64" : "i686");
        REQUIRE(read.imports.size() == 2);
        CHECK_EQ(joined(read.imports[0].functions), "GetProcAddress\nSleep\n");
        CHECK_EQ(read.imports[1].dll, "msvcrt.dll");
    }
}

TEST(imports_each_core_rule_fails_on_its_cause) {
    const Dll sleep{"KERNEL32.dll", {"Sleep"}};
    const Pe only_sleep = pe({sleep});
    const auto image = [](Pe base, const std::function<void(Pe&)>& change) {
        change(base);
        return base.build();
    };
    const auto dll = [&](const std::function<void(Dll&)>& change) {
        return image(only_sleep, [&](Pe& p) { change(p.imports[0]); });
    };
    const auto bytes = [](std::size_t at, char value) {
        Bytes data = Pe{}.build();
        data[at] = static_cast<std::uint8_t>(value);
        return data;
    };
    const auto cut = [](std::size_t size) {
        Bytes data = Pe{}.build();
        data.resize(size);
        return data;
    };
    const auto directory = [&](std::uint32_t index, std::uint32_t rva, std::uint32_t size) {
        return image({}, [&](Pe& p) { p.directories[index] = {rva, size}; });
    };
    const auto last = [&](Row row) { return image(only_sleep, [&](Pe& p) { p.last_rows = {row}; }); };
    const auto built = [](std::vector<Dll> imports, bool wide = false) { return pe(std::move(imports), wide).build(); };

    struct Rule {
        const char* violation;
        Bytes bad, good;  // good empty: the default image
    };
    const Rule rules[] = {
        {"no MZ header", bytes(0, 'Z'), {}},
        {"no PE signature", bytes(0x41, 'X'), {}},
        {"truncated", cut(0x60), {}},
        {"runs past the end of the file", cut(kFileAlign + 0x10), {}},
        {"neither i386 nor x86-64", image({}, [](Pe& p) { p.machine = 0x01C4; }), {}},
        {"does not match machine", image({}, [](Pe& p) { p.wide = true; p.magic = 0x10B; }), {}},
        {"data directories do not fit", image({}, [](Pe& p) { p.directory_count = 17; }), {}},
        {"no import directory", directory(kImportDirectory, 0, 0), {}},
        {"no import directory", image({}, [](Pe& p) { p.directory_count = 1; }), {}},
        {"import directory is empty", built({}), {}},
        {"maps to no section", directory(kImportDirectory, 0x9000, 40), {}},
        {"runs past the file data", image(only_sleep, [](Pe& p) {
             p.other = "x";
             p.other_virtual_extra = 0x100;
             p.imports[0].name_rva = kOther + 0x10;
         }), {}},
        {"maps to no section", dll([](Dll& d) { d.name_rva = 0x8000; }), only_sleep.build()},
        {"maps to no section", dll([](Dll& d) { d.first_thunk = 0x8000; d.original_thunk = false; }),
         dll([](Dll& d) { d.original_thunk = false; })},
        {"has no name", last({kIdata, 0, 0, 0, kIdata}), {}},
        {"has no FirstThunk", last({kIdata, 0, 0, kIdata, 0}), {}},
        {"is not all zero", last({0, 1, 0, 0, 0}), {}},
        {"msvcrt.dll: no function imported by name", built({sleep, {"msvcrt.dll", {}}}),
         built({sleep, {"msvcrt.dll", {"malloc"}}})},
        {"KERNEL32.dll: import by ordinal 17: not audited", dll([](Dll& d) { d.thunks = {kOrdinal32 | 17}; }), {}},
        {"KERNEL32.dll: import by ordinal 4660: not audited",
         built({{"KERNEL32.dll", {"Sleep"}, {kOrdinal64 | 0x1234}}}, true), built({sleep}, true)},
        {"neither an ordinal nor a name RVA", built({{"KERNEL32.dll", {}, {1ull << 62}}}, true), {}},
        {"KERNEL32.dll: bound import descriptor", dll([](Dll& d) { d.stamp = 0xFFFFFFFF; }), {}},
        {"KERNEL32.dll: bound import descriptor", dll([](Dll& d) { d.forwarder = 0xFFFFFFFF; }), {}},
        {"bound-import directory present", directory(kBoundImportDirectory, 0x1F0, 0x20), {}},
        {"delay-import directory present", directory(kDelayImportDirectory, kOther, 0x40), {}},
        {"not a plain printable ASCII name", built({{"KERNEL32.dll", {"Sl\x01" "eep"}}}), {}},
        {"not a plain printable ASCII name", built({{"KERNEL32\xe9.dll", {"Sleep"}}}), {}},
        {"not a plain printable ASCII name", built({{"KERNEL32.dll", {""}}}), {}},
        {"is not terminated", image(only_sleep, [](Pe& p) {
             p.other = std::string(600, 'K');
             p.imports[0].name_rva = kOther;
         }), {}},
        // A DLL name or a whole name table may lie outside .idata; both are followed.
        {"DLL not allowed: USER32.dll", built({sleep, {"USER32.dll", {"MessageBoxW"}, {}, true}}),
         built({sleep, {"msvcrt.dll", {"malloc"}, {}, true}})},
        {"KERNEL32.dll!GetThreadId is not in the allowlist for i686",
         built({{"KERNEL32.dll", {"Sleep", "GetThreadId"}, {}, false, true}}),
         built({{"KERNEL32.dll", {"Sleep", "GetProcAddress"}, {}, false, true}})},
        {"KERNEL32.dll!GetThreadId is not in the allowlist for i686",
         built({{"KERNEL32.dll", {"GetThreadId"}, {}, false, false, false}}),
         built({{"KERNEL32.dll", {"GetProcAddress"}, {}, false, false, false}})},
        {"KERNEL32.dll!GetTickCount64 is not in the allowlist for x86_64",
         built({{"KERNEL32.dll", {"RtlUnwindEx", "GetTickCount64"}}}, true),
         built({{"KERNEL32.dll", {"RtlUnwindEx", "GetTickCount"}}}, true)},
        {"KERNEL32.dll!RtlUnwindEx is not in the allowlist for i686", built({{"KERNEL32.dll", {"RtlUnwindEx"}}}), {}},
        {"msvcrt.dll!strcpy_s is not in the allowlist for i686", built({{"msvcrt.dll", {"strcpy_s"}}}),
         built({{"msvcrt.dll", {"strlen"}}})},
        {"msvcrt.dll!_iob is not in the allowlist for x86_64", built({{"msvcrt.dll", {"_iob"}}}, true),
         built({{"msvcrt.dll", {"__iob_func"}}}, true)},
        {"operating system version 5.2 is above 5.1", image({}, [](Pe& p) { p.os = {5, 2}; }), {}},
        {"subsystem version 6.0 is above 5.1", image({}, [](Pe& p) { p.subsystem_version = {6, 0}; }),
         image({}, [](Pe& p) { p.subsystem_version = {4, 9}; })},
        {"subsystem version 5.3 is above 5.2",
         image({}, [](Pe& p) { p.wide = true; p.subsystem_version = {5, 3}; }),
         image({}, [](Pe& p) { p.wide = true; p.subsystem_version = {5, 2}; })},
    };
    for (const Rule& rule : rules) {
        const auto violations = core(rule.bad);
        test::report(mentions(violations, rule.violation), __FILE__, __LINE__,
                     std::string(rule.violation) + ", got: " + joined(violations));
        test::report(core(rule.good.empty() ? Pe{}.build() : rule.good).empty(), __FILE__, __LINE__,
                     std::string("clean image refused beside: ") + rule.violation);
    }
}

TEST(imports_reading_stops_at_the_first_all_zero_descriptor) {
    Pe image = pe({{"KERNEL32.dll", {"Sleep"}}});
    image.last_rows = {{0, 0, 0, 0, 0}, {kIdata, 0, 0, kIdata, kIdata}};
    CHECK_EQ(joined(core(image.build())), "");
    CHECK_EQ(read_image(image.build(), false).imports.size(), 1u);
}

TEST(imports_shipped_allowlist_keeps_vista_functions_out) {
    const Allowlist& allow = shipped_allowlist();
    CHECK(allow.limits == (std::map<std::string, Version>{{"i686", {5, 1}}, {"x86_64", {5, 2}}}));
    CHECK(allow.functions.size() == 2 && allow.functions.count("kernel32.dll") && allow.functions.count("msvcrt.dll"));
    for (const char* machine : {"i686", "x86_64"}) {
        CHECK(allow.allows("kernel32.dll", machine, "GetProcAddress"));
        for (const char* newer : {"GetThreadId", "InitializeConditionVariable", "SleepConditionVariableCS",
                                  "WakeAllConditionVariable", "WakeConditionVariable", "GetTickCount64"})
            CHECK(!allow.allows("kernel32.dll", machine, newer));
    }
}

TEST(imports_malformed_allowlists_are_refused) {
    const Folder folder;
    const std::string limits = "[header-version-limit]\ni686 5.1\nx86_64 5.2\n";
    CHECK_EQ(read_allowlist(folder.write("good.txt", limits + "[A.dll] # both\r\n  Sleep  # why\n")).functions.size(), 1u);
    for (const std::string& text :
         {"GetProcAddress\n" + limits, limits + "[KERNEL32.dll arm64]\nSleep\n", limits + "[KERNEL32.dll]\nnot a name\n",
          limits + "[KERNEL32.dll x86_64 i686]\nSleep\n", std::string("[KERNEL32.dll]\nSleep\n"),
          std::string("[header-version-limit]\ni686 5.1\n"), limits + "i686 5.1\n",
          std::string("[header-version-limit]\ni686 5.1\nx86_64 5\n"),
          std::string("[header-version-limit]\ni686 5.1\narm64 6.2\nx86_64 5.2\n"),
          std::string("[header-version-limit i686]\ni686 5.1\nx86_64 5.2\n")}) {
        const std::string file = folder.write("bad.txt", text);
        bool refused = false;
        try {
            read_allowlist(file);
        } catch (const std::runtime_error&) {
            refused = true;
        }
        test::report(refused, __FILE__, __LINE__, "accepted:\n" + text);
    }
}

TEST(imports_desktop_policy) {
    for (const bool wide : {false, true}) {
        const Bytes data = desktop(wide).delay("USER32.dll", "MessageBoxW").build();
        CHECK_EQ(joined(ui(data)), "");
        const Import last = read_image(data, true).imports.back();
        CHECK(last.delay && last.dll == "USER32.dll" && last.functions == std::vector<std::string>{"MessageBoxW"});
    }
    for (const char* dll : {"nvapi64.dll", "nvml.dll", "drutacore.dll", "vcruntime140.dll", "ucrtbase.dll",
                            "api-ms-win-core-path-l1-1-0.dll", "ole32.dll"}) {
        CHECK(mentions(ui(pe({{dll, {"SomeExport"}}}, true).build()), std::string("unexpected dependency: ") + dll));
        CHECK(mentions(ui(desktop().delay(dll, "SomeExport").build()), std::string(dll) + " (delay import)"));
    }
    CHECK(mentions(ui(pe({{"USER32.dll", {"GetDpiForWindow"}}}, true).build()), "USER32.dll!GetDpiForWindow"));
    CHECK(mentions(ui(desktop().delay("USER32.dll", "GetDpiForWindow").build()), "USER32.dll!GetDpiForWindow"));
    CHECK(mentions(ui(desktop().delay("USER32.dll", "MessageBoxW", 0).build()), "RVA-based"));
    Pe image = desktop();
    image.directories[kDelayImportDirectory] = {0, 64};
    CHECK(mentions(ui(image.build()), "size but no RVA"));
    image = desktop();
    image.os = {6, 1};
    CHECK_EQ(joined(ui(image.build())), "operating system header 6.1 exceeds Windows 6.0\n");
    image = desktop();
    image.subsystem_version = {6, 1};
    CHECK_EQ(joined(ui(image.build())), "subsystem header 6.1 exceeds Windows 6.0\n");
    image = desktop();
    CHECK(mentions(ui(image.build(), true), "PE subsystem 2 is not Windows console (3)"));
    image.subsystem = 3;
    CHECK_EQ(joined(ui(image.build(), true)), "");
    CHECK(mentions(ui(image.build()), "PE subsystem 3 is not Windows GUI (2)"));
}

TEST(imports_legacy_package_checks_every_target_map) {
    const Folder folder;
    const auto inventory = [&](const char* user32) {
        return std::string("[kernel32.dll]\n1=GetProcAddress\n2=Sleep\n3\n[D3D9.dll]\n1=Direct3DCreate9\n[user32.dll]\n1=") +
               user32 + "\n";
    };
    folder.write("5.2.3790.txt", "\xef\xbb\xbf" + inventory("GetDC"));
    folder.write("6.0.6000.txt", inventory("SetProcessDPIAware"));
    folder.write("6.1.7600.txt", inventory("SetProcessDPIAware"));
    const std::vector<ExportMap> maps = read_legacy_exports(folder.path);
    Pe image = desktop();
    CHECK(mentions(ui(image.build(), false, &maps), "exceeds Windows 5.2"));
    image.os = image.subsystem_version = {5, 2};
    CHECK_EQ(joined(ui(image.build(), false, &maps)), "");
    image.wide = false;
    CHECK(mentions(ui(image.build(), false, &maps), "requires an x86_64 PE"));
    image.wide = true;
    image.delay("user32.dll", "SetProcessDPIAware");
    CHECK_EQ(joined(ui(image.build(), false, &maps)),
             "user32.dll!SetProcessDPIAware is absent from x64 Windows 5.2.3790\n");

    const std::string binary = folder.write("preview.exe", image.build()), directory = folder.path.string();
    CHECK_EQ(run({"--legacy-x64-exports", directory, binary}), 1);
    folder.write("6.0.6000.txt", std::string("[kernel32.dll]\ntruncated row\n"));
    CHECK_EQ(run({"--legacy-x64-exports", directory, binary}), 2);
    folder.write("6.0.6000.txt", std::string("[user32.dll]\n1=GetDC\n"));
    CHECK_EQ(run({"--legacy-x64-exports", directory, binary}), 2);
    fs::remove(folder.path / "6.0.6000.txt");
    CHECK_EQ(run({"--legacy-x64-exports", directory, binary}), 2);
}

TEST(imports_command_line) {
    const Folder folder;
    const std::string allowlist = DRUTA_NATIVE_DIR "/tools/xp-imports.txt";
    const std::string clean = folder.write("clean.dll", Pe{}.build());
    CHECK_EQ(run({"--allowlist", allowlist, clean}), 0);
    CHECK_EQ(run({"--allowlist", allowlist, folder.path.string()}), 0);
    const std::string bad = folder.write("bad.EXE", pe({{"KERNEL32.dll", {"GetThreadId"}}}).build());
    CHECK_EQ(run({"--allowlist", allowlist, "--quiet", folder.path.string()}), 1);
    CHECK_EQ(run({"--allowlist", allowlist, folder.write("text.txt", std::string("text"))}), 1);
    CHECK_EQ(run({"--allowlist", allowlist, (folder.path / "missing.dll").string()}), 2);
    CHECK_EQ(run({"--allowlist", allowlist}), 2);
    CHECK_EQ(run({"--allowlist", bad, clean}), 2);

    const std::string binary = folder.write("preview.exe", desktop().build());
    const fs::path report = folder.path / "new" / "imports.json";
    const auto recorded = [&] { return nlohmann::json::parse(std::ifstream(report)); };
    CHECK_EQ(run({binary, "--report", report.string()}), 0);
    CHECK(recorded()["passed"] == true && recorded()["violations"].empty());
    const Bytes data = desktop().build();
    CHECK(recorded()["sha256"] == druta::sha256_hex(data.data(), data.size()));
    CHECK(recorded()["imports"][1]["dll"] == "D3D9.dll" && recorded()["os_version"] == Version({6, 0}));
    folder.write("preview.exe", std::string("invalid"));
    CHECK_EQ(run({binary, "--report", report.string()}), 1);
    CHECK(recorded()["passed"] == false && recorded()["machine"].is_null());
    CHECK_EQ(run({binary, "--subsystem", "native"}), 2);
    CHECK_EQ(run({binary, "--unknown"}), 2);
    CHECK_EQ(run({}), 2);
}

// The reader must answer, whatever the bytes. What matters is that nothing
// reads outside the image; a sanitized build makes that visible.
TEST(imports_damaged_images_are_refused_without_a_crash) {
    const Bytes images[] = {Pe{}.build(), desktop(false).delay("USER32.dll", "MessageBoxW").build(),
                            desktop(true).delay("USER32.dll", "MessageBoxW").build()};
    std::mt19937 random(20261227);
    const auto pick = [&](std::size_t limit) { return random() % static_cast<std::uint32_t>(limit); };
    for (const Bytes& image : images) {
        for (std::size_t size = 0; size < image.size(); ++size) {
            const Bytes cut(image.begin(), image.begin() + static_cast<std::ptrdiff_t>(size));
            if (read_image(cut, false).problems.empty() || read_image(cut, true).problems.empty()) {
                CHECK_EQ(size, image.size());
                break;
            }
        }
        for (int round = 0; round < 20000; ++round) {
            Bytes data = image;
            for (std::uint32_t change = pick(4); change < 4; ++change) {
                static constexpr std::uint32_t edges[] = {0, 1, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0xFFFFFFF0, kIdata, kOther};
                // Headers and the start of each section hold every structure.
                const std::size_t at = pick(3) * kFileAlign + pick(kFileAlign - 4);
                put(data, at, pick(2) ? edges[pick(std::size(edges))] : random(), 1ull << pick(3));
            }
            ui(data);
            core(data);
        }
    }
    // Every descriptor shares one long thunk table.
    Pe shared;
    shared.imports = {{"KERNEL32.dll", std::vector<std::string>(1, "Sleep")}};
    Area area{kOther};
    const std::uint32_t hint = area.add(std::string("\0\0S\0", 4)), table = area.add("", 4);
    for (int i = 0; i < 60000; ++i) area.add(shared.thunk(hint), 4);
    area.add(shared.thunk(0), 4);
    shared.other.assign(area.bytes.begin(), area.bytes.end());
    shared.last_rows.assign(100, {table, 0, 0, hint + 2, table});
    CHECK(mentions(core(shared.build()), "too many imports"));
}
