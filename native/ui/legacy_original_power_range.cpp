// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "legacy_original_power_range.h"
#include "profile_io.h"
#include "../src/core/sha256.h"
#include <windows.h>
#include <algorithm>
#include <cstring>
#include <memory>
#include <regex>
#include <set>
#include <stdexcept>

namespace druta::ui {
namespace {
using Json = ProfileJson;
using Path = std::filesystem::path;
constexpr size_t rom_capacity = 0xfa000;
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
struct File {
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~File() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};
using Files = std::vector<std::unique_ptr<File>>;

// Pin the directories and each direct child against replacement until all evidence agrees.
HANDLE open_child(Files& files, const Path& path, bool directory, bool optional = false) {
    auto file = std::make_unique<File>();
    file->handle = CreateFileW(path.c_str(), directory ? FILE_READ_ATTRIBUTES : GENERIC_READ,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT |
        (directory ? FILE_FLAG_BACKUP_SEMANTICS : FILE_ATTRIBUTE_NORMAL), nullptr);
    if (file->handle == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        if (optional && (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)) return INVALID_HANDLE_VALUE;
        throw std::runtime_error("Cannot open legacy receipt evidence");
    }
    BY_HANDLE_FILE_INFORMATION info{};
    require(GetFileInformationByHandle(file->handle, &info) &&
            !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
            bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == directory,
            "Invalid legacy receipt file or directory");
    const auto handle = file->handle;
    files.push_back(std::move(file));
    return handle;
}
std::vector<uint8_t> read_bytes(HANDLE handle, size_t minimum, size_t maximum) {
    LARGE_INTEGER size{};
    require(GetFileSizeEx(handle, &size) && size.QuadPart >= static_cast<LONGLONG>(minimum) &&
            size.QuadPart <= static_cast<LONGLONG>(maximum), "Invalid legacy evidence size");
    std::vector<uint8_t> bytes(static_cast<size_t>(size.QuadPart));
    DWORD got = 0;
    require(ReadFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr) &&
            got == bytes.size(), "Incomplete legacy evidence");
    return bytes;
}
Json document(HANDLE handle, size_t limit) {
    const auto bytes = read_bytes(handle, 2, limit);
    std::vector<std::set<std::string>> keys;
    auto parsed = Json::parse(bytes, [&](int depth, Json::parse_event_t event, Json& value) {
        require(depth < 64, "Legacy receipt JSON nesting too deep");
        if (event == Json::parse_event_t::object_start) keys.emplace_back();
        if (event == Json::parse_event_t::object_end) keys.pop_back();
        if (event == Json::parse_event_t::key)
            require(keys.back().insert(value.get<std::string>()).second, "Duplicate legacy receipt key");
        return true;
    });
    require(parsed.is_object(), "Expected a legacy receipt object");
    return parsed;
}
bool image_key(const std::string& name) {
    static const std::regex key("vbios|romoverride[0-9a-f]{2}",std::regex::icase);
    return std::regex_match(name,key);
}
bool has_image(const Json& snapshot) {
    require(snapshot.is_object(), "Missing legacy registry snapshot");
    for (auto it=snapshot.begin(); it!=snapshot.end(); ++it) if (image_key(it.key())) return true;
    return false;
}
Json snapshot(const PowerWeightRegistrySnapshot& observed) {
    Json out = Json::object();
    for (const auto& item : observed) {
        const auto& bytes = item.bytes;
        Json value;
        if (item.type == REG_BINARY) {
            static constexpr char digits[] = "0123456789abcdef";
            std::string hex;
            hex.reserve(bytes.size()*2);
            for (uint8_t b : bytes) { hex += digits[b>>4]; hex += digits[b&15]; }
            value = std::move(hex);
        } else if (item.type == REG_DWORD || item.type == REG_QWORD) {
            const size_t size = item.type == REG_DWORD ? 4 : 8;
            require(bytes.size() == size, "Malformed legacy registry integer");
            uint64_t number = 0;
            std::memcpy(&number, bytes.data(), size);
            value = number;
        } else if (item.type == REG_SZ || item.type == REG_EXPAND_SZ || item.type == REG_MULTI_SZ) {
            require(bytes.size()%sizeof(wchar_t)==0, "Malformed legacy registry string");
            std::wstring wide(bytes.size()/sizeof(wchar_t),0);
            if (!bytes.empty()) std::memcpy(wide.data(),bytes.data(),bytes.size());
            if (item.type == REG_MULTI_SZ) {
                value = Json::array();
                size_t pos=0;
                while (pos < wide.size() && wide[pos]) {
                    const auto end = wide.find(L'\0',pos);
                    require(end != std::wstring::npos, "Malformed legacy registry string list");
                    value.push_back(Path(wide.substr(pos,end-pos)).u8string());
                    pos=end+1;
                }
                require(wide.find_first_not_of(L'\0',pos)==std::wstring::npos, "Malformed legacy registry string list");
            } else {
                if (!wide.empty() && !wide.back()) wide.pop_back();
                value = Path(wide).u8string();
            }
        } else {
            throw std::runtime_error("Unrecognized Python registry encoding");
        }
        out[Path(item.name).u8string()] = {{"type",item.type},{"value",value}};
    }
    return out;
}
std::string digest(const Json& hash) {
    static const std::regex shape("[0-9a-f]{64}");
    const auto text = hash.get<std::string>();
    require(std::regex_match(text,shape),"Invalid legacy image hash");
    return text;
}
Path receipt_path(const Path& directory, const Json& link) {
    const auto text = link.get<std::string>();
    require(text.size()<=32767 && text.find('\0')==std::string::npos,"Invalid legacy receipt link");
    const auto path = std::filesystem::u8path(text);
    static const std::regex name("[0-9a-f]{32}\\.json");
    require(path.is_absolute() && _wcsicmp(path.parent_path().c_str(),directory.c_str())==0 &&
            std::regex_match(path.filename().u8string(), name),"Legacy receipt outside its directory");
    return directory/path.filename();
}
} // namespace

std::optional<std::vector<uint8_t>> legacy_original_power_image(
    const PowerWeightCapture& capture, const Path& directory, const PowerWeightRegistryReader& reader) {
    require(capture.windows.has_value() && directory.is_absolute(), "Missing legacy capture target");
    Files files;
    if (open_child(files,directory.parent_path(),true,true)==INVALID_HANDLE_VALUE ||
        open_child(files,directory,true,true)==INVALID_HANDLE_VALUE) return std::nullopt;
    const auto& target = *capture.windows;
    std::string instance = target.instance_id;
    for (char& c : instance) {
        require(static_cast<unsigned char>(c) < 128, "Unsupported legacy instance identity");
        if (c >= 'A' && c <= 'Z') c += 'a'-'A';
    }
    const auto id = sha256_hex(reinterpret_cast<const uint8_t*>(instance.data()), instance.size());
    auto pointer = open_child(files, directory/("active-"+id.substr(0,24)+".json"), false,true);
    if (pointer == INVALID_HANDLE_VALUE) return std::nullopt;
    Json link = document(pointer,32768).at("receipt");
    if (link.is_null()) return std::nullopt;

    require(capture.image.size()>=32 && capture.image.size()<=rom_capacity,"Missing running legacy image");
    const auto observed = snapshot(read_legacy_power_registry(target,reader));
    require(capture.registry.has_value(),"Missing paired registry snapshot");
    Json image_values = Json::object();
    for (auto it=observed.begin(); it!=observed.end(); ++it) {
        if (image_key(it.key()) || _stricmp(it.key().c_str(),"EnableGpuFirmware")==0)
            image_values[it.key()] = it.value();
    }
    require(snapshot(*capture.registry)==image_values,"Legacy registry differs from paired capture");
    Json expected = observed;
    const Json identity = {{"slot",target.slot},{"instance_id",target.instance_id},{"driver_key",target.driver_key}};
    std::string expected_hash = sha256_hex(capture.image.data(),capture.image.size());
    std::set<Path> seen;
    std::optional<std::vector<uint8_t>> original;
    while (!link.is_null()) {
        auto path = receipt_path(directory,link);
        require(seen.size()<256 && seen.insert(path).second,"Cyclic or overly long legacy receipt chain");
        const auto receipt = document(open_child(files,path,false),8*1024*1024);
        require(receipt.at("schema").is_number_integer() && receipt.at("schema")==1 &&
                receipt.at("id")==path.stem().u8string() && receipt.at("state")=="active" &&
                receipt.at("target")==identity,"Legacy receipt identity or state differs");
        const auto& before = receipt.at("before");
        const auto& after = receipt.at("after");
        require(before.is_object() && after.is_object() && after.dump()==expected.dump(),"Legacy managed registry differs");
        const auto& before_hash = receipt.at("before_image_sha256");
        const auto& after_hash = receipt.at("after_image_sha256");
        if (before_hash.is_null() && after_hash.is_null()) {
            require(!has_image(before) && !has_image(after) && receipt.at("changes").is_object() &&
                    receipt.at("changes").empty(),"Legacy image receipt is missing hashes");
        } else {
            require(digest(after_hash)==expected_hash,"Legacy running image or chain hash differs");
            expected_hash = digest(before_hash);
            path.replace_extension(".rom");
            auto bytes = read_bytes(open_child(files,path,false),32,rom_capacity);
            require(sha256_hex(bytes.data(),bytes.size())==expected_hash,"Legacy original image hash differs");
            original = std::move(bytes);
        }
        expected = before;
        link = receipt.at("parent");
    }
    require(!has_image(expected),"Legacy chain began with an unowned image");
    require(snapshot(read_legacy_power_registry(target,reader))==observed,"Legacy registry changed during capture");
    return original ? std::move(original) : std::make_optional(capture.image);
}

std::optional<std::vector<uint8_t>> legacy_original_power_image(const PowerWeightCapture& capture) {
    const wchar_t* variable = L"LOCALAPPDATA";
    DWORD size = GetEnvironmentVariableW(variable,nullptr,0);
    if (!size) {
        variable = L"USERPROFILE";
        size = GetEnvironmentVariableW(variable,nullptr,0);
    }
    require(size>1,"Cannot resolve Python receipt directory");
    std::wstring root(size,0);
    DWORD length = GetEnvironmentVariableW(variable,root.data(),size);
    require(length && length<size,"Python receipt directory changed");
    root.resize(length);
    auto result = legacy_original_power_image(capture,Path(root)/L"Druta"/L"registry-overrides",{});
    if (result) {
        const auto fresh = resolve_voltage_scaffold_windows_target(capture.adapter,capture.target);
        require(fresh.slot==capture.windows->slot && fresh.instance_id==capture.windows->instance_id &&
                fresh.driver_key==capture.windows->driver_key,"Legacy Windows target changed during capture");
    }
    return result;
}
} // namespace druta::ui
