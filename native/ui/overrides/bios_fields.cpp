// Copyright (C) 2026 Thermetery Technology Co Limited
// Table layouts adapted from the NVIDIA VBIOS Vix Editor, Copyright (C) 2026 panchovix.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "bios_fields_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <set>

namespace druta::ui::overrides {
namespace {

constexpr const char* kSource =
    "https://github.com/Panchovix/nvidia-vbios-vix-editor/tree/b0921c9d83046ee140a082e692be5ba3cc9da465";
constexpr int kSchema = 1;
constexpr std::size_t kLargestImage = 16 * 1024 * 1024;
constexpr std::uint16_t kNvidia = 0x10DE;

std::string offset_text(std::uint64_t value) {
    char text[24];
    std::snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(value));
    return text;
}

// The next occurrence of pattern that lies entirely inside [from, to).
template <std::size_t N>
std::optional<std::size_t> find(const Bytes& bytes, const std::uint8_t (&pattern)[N], std::size_t from,
                                std::size_t to) {
    if (from >= to) return std::nullopt;
    const auto end = bytes.begin() + static_cast<std::ptrdiff_t>(to);
    const auto found = std::search(bytes.begin() + static_cast<std::ptrdiff_t>(from), end, pattern, pattern + N);
    if (found == end) return std::nullopt;
    return static_cast<std::size_t>(found - bytes.begin());
}

}  // namespace

// ---- the image structure ------------------------------------------------------------------------------

BiosImage::BiosImage(Bytes image) : bytes_(std::move(image)) {
    require(bytes_.size() >= 0x1A && bytes_.size() <= kLargestImage,
            "VBIOS capture size is outside the bounded parser", kLayout);
    find_images();
    const auto nvidia_legacy = [](const PciImage& image) { return image.type == 0 && image.vendor == kNvidia; };
    if (std::count_if(images_.begin(), images_.end(), nvidia_legacy) != 1 || !nvidia_legacy(legacy()) ||
        legacy().start != 0 || !legacy().complete)
        bad_layout("expected one complete NVIDIA legacy image at offset zero");
    for (const PciImage& next : images_)
        if (next.start == legacy().end() && next.type == 3) efi_ = &next;
    if (efi_) {
        const bool paired = (efi_->vendor == 0 && efi_->device == 0) ||
                            (efi_->vendor == kNvidia && (efi_->device == 0 || efi_->device == legacy().device));
        if (!efi_->complete || !paired) bad_layout("inconsistent or truncated EFI image");
    }
    find_tokens();
    const BitToken* selector = token('i');
    if (!selector || selector->version != 2 || selector->size < 5)
        bad_layout("no understood BIT i version selector");
    version_ = dword(selector->offset);
    oem_revision_ = byte(selector->offset + std::size_t{4});
    find_objects();
}

void BiosImage::check(std::uint64_t offset, std::size_t size) const {
    if (size > bytes_.size() || offset > bytes_.size() - size)
        bad_layout("capture does not contain " + offset_text(offset) + "+" + std::to_string(size));
}
Bytes BiosImage::span(std::size_t offset, std::size_t size) const {
    check(offset, size);
    const auto first = bytes_.begin() + static_cast<std::ptrdiff_t>(offset);
    return {first, first + static_cast<std::ptrdiff_t>(size)};
}
std::uint8_t BiosImage::byte(std::size_t at) const {
    require(at < bytes_.size(), "index out of range", kLayout);
    return bytes_[at];
}
std::uint16_t BiosImage::word(std::size_t at) const {
    check(at, 2);
    return u16(bytes_, at);
}
std::int16_t BiosImage::signed_word(std::size_t at) const { return static_cast<std::int16_t>(word(at)); }
std::uint32_t BiosImage::dword(std::size_t at) const {
    check(at, 4);
    return u32(bytes_, at);
}
std::int32_t BiosImage::signed_dword(std::size_t at) const { return static_cast<std::int32_t>(dword(at)); }
float BiosImage::real(std::size_t at) const {
    check(at, 4);
    return f32(bytes_, at);
}

void BiosImage::find_images() {
    for (std::size_t start = 0; start + 26 <= bytes_.size(); start += 512) {
        const bool pci = bytes_[start] == 0x55 && bytes_[start + 1] == 0xAA;
        const bool npds = bytes_[start] == 'V' && bytes_[start + 1] == 'N';
        if (!pci && !npds) continue;
        const std::size_t at = start + word(start + 24);
        if (at + 4 > bytes_.size() || std::memcmp(&bytes_[at], pci ? "PCIR" : "NPDS", 4) != 0) continue;
        check(at, 24);
        const std::size_t size = word(at + 16) * std::size_t{512}, header_size = word(at + 10);
        if (at < start + 26 || header_size < 24 || size == 0 || at + header_size > start + size)
            bad_layout("invalid PCI/NPDS header geometry");
        check(at, header_size);
        images_.push_back({start, size, at, word(at + 4), word(at + 6), byte(at + 20), (byte(at + 21) & 0x80) != 0,
                           start + size <= bytes_.size(), npds});
    }
    for (std::size_t i = 1; i < images_.size(); ++i)
        if (images_[i - 1].end() > images_[i].start) bad_layout("overlapping PCI/NPDS images");
}

const BitToken* BiosImage::token(char id) const {
    const auto found = std::find_if(tokens_.begin(), tokens_.end(), [&](const BitToken& t) { return t.id == id; });
    return found == tokens_.end() ? nullptr : &*found;
}

void BiosImage::find_tokens() {
    static constexpr std::uint8_t signature[] = {0xFF, 0xB8, 'B', 'I', 'T', 0};
    const std::size_t end = legacy().end();
    std::size_t directories = 0;
    for (auto at = find(bytes_, signature, 0, end); at; at = find(bytes_, signature, *at + 1, end)) {
        check(*at, 12);
        const std::size_t header_size = byte(*at + 8), stride = byte(*at + 9), count = byte(*at + 10);
        if (header_size < 12 || stride < 6 || !count || *at + header_size + stride * count > end)
            bad_layout("invalid BIT dimensions");
        std::uint8_t sum = 0;
        for (std::size_t i = 0; i < header_size; ++i) sum = static_cast<std::uint8_t>(sum + byte(*at + i));
        if (sum) bad_layout("BIT header checksum mismatch");
        tokens_.clear();
        for (std::size_t i = 0; i < count; ++i) {
            const std::size_t entry = *at + header_size + stride * i;
            const BitToken found{static_cast<char>(byte(entry)), byte(entry + 1), word(entry + 2), word(entry + 4)};
            if (token(found.id) || std::size_t{found.offset} + found.size > end)
                bad_layout("duplicate or out-of-bounds BIT token");
            tokens_.push_back(found);
        }
        ++directories;
    }
    if (directories != 1) bad_layout("expected one BIT directory, found " + std::to_string(directories));
}

// The object directory belongs to the signed metadata image right after the EFI
// image. Its signature elsewhere in the payload means nothing.
void BiosImage::find_objects() {
    if (!efi_) return;
    const auto metadata = std::find_if(images_.begin(), images_.end(), [&](const PciImage& image) {
        return image.start == efi_->end() && image.type == 0xE0 && !image.npds;
    });
    if (metadata == images_.end()) return;
    if (metadata->vendor != kNvidia) bad_layout("inconsistent metadata image");
    std::size_t last_end = 0;
    for (const PciImage& image : images_) last_end = std::max(last_end, image.end());

    static constexpr std::uint8_t signature[] = {3, 0, 0, 0, 16, 0, 0, 0};  // version, header size
    constexpr std::size_t header_size = 16, stride = 60;
    std::size_t directories = 0;
    for (auto at = find(bytes_, signature, metadata->start, metadata->header); at;
         at = find(bytes_, signature, *at + 1, metadata->header)) {
        const std::size_t count = dword(*at + 8);
        if (count < 2 || count > 1024 || dword(*at + 12) != legacy().device) continue;
        const std::size_t data = *at + header_size + stride * count;
        if (data > metadata->header) continue;
        // Objects past the end of a short capture are listed but cannot own a field.
        std::vector<BiosObject> objects;
        std::set<std::uint32_t> ids;
        for (std::size_t i = 0; i < count; ++i) {
            const std::size_t entry = *at + header_size + stride * i;
            const std::uint64_t offset = std::uint64_t{data} + dword(entry + 4);
            const std::size_t size = dword(entry + 8);
            if (!size || size > kLargestImage || offset + size > last_end) break;
            objects.push_back({dword(entry), static_cast<std::size_t>(offset), size});
            ids.insert(objects.back().id);
        }
        if (objects.size() != count || objects[0].id != 0xFB || objects[1].id != 0xBE ||
            objects[1].offset != metadata->header)
            continue;
        if (ids.size() != count) bad_layout("duplicate object IDs");
        objects_ = std::move(objects);
        ++directories;
    }
    if (directories != 1) bad_layout("no unique bounded v3 metadata object directory");
}

std::size_t BiosImage::pointer(char id, std::size_t offset) const {
    const std::string name = std::string("BIT ") + id + "+" + offset_text(offset);
    const BitToken* found = token(id);
    if (!found || found->version != 2 || offset + 4 > found->size) bad_layout(name + " is absent or unrecognized");
    std::uint64_t at = dword(found->offset + offset);
    if (!at) bad_layout(name + " is not populated");
    if (efi_ && at >= legacy().size) at += efi_->size;  // stored offsets do not count the EFI image
    check(at, 4);
    if (efi_ && efi_->start <= at && at < efi_->end()) bad_layout("table pointer addresses EFI code");
    return static_cast<std::size_t>(at);
}

std::optional<std::uint32_t> BiosImage::own(std::size_t offset, std::size_t size,
                                            std::optional<std::uint32_t> expected) const {
    check(offset, size);
    const auto contains = [&](std::size_t start, std::size_t length) {
        return start <= offset && offset + size <= start + length;
    };
    if (has_objects() && offset >= legacy().end()) {
        const BiosObject* owner = nullptr;
        std::size_t owners = 0;
        for (const BiosObject& object : objects_)
            if (contains(object.offset, object.size)) owner = &object, ++owners;
        if (owners != 1 || (expected && owner->id != *expected))
            bad_layout("field/table lacks its expected object owner " +
                       (expected ? std::to_string(*expected) : std::string("None")));
        return owner->id;
    }
    if (std::count_if(images_.begin(), images_.end(), [&](const PciImage& image) {
            return image.type != 3 && contains(image.start, image.size);
        }) != 1)
        bad_layout("table crosses image ownership boundary");
    return std::nullopt;
}

BiosTable BiosImage::table(const std::string& name, char id, std::size_t offset,
                           const std::vector<TableShape>& shapes, std::optional<std::uint32_t> owner) const {
    const std::size_t at = pointer(id, offset);
    const TableShape shape{byte(at), byte(at + 1), byte(at + 2)};
    const std::uint8_t count = byte(at + 3);
    if (!count || std::find(shapes.begin(), shapes.end(), shape) == shapes.end())
        bad_layout("unrecognized " + name + " table geometry");
    const std::size_t size = shape.header_size + std::size_t{shape.stride} * count;
    const auto object = own(at, size, owner);
    return {at, size, shape, count, object};
}

// ---- field records --------------------------------------------------------------------------------------

Json number(double value) {
    if (value == std::floor(value)) {
        if (value >= 0 && value < 18446744073709551616.0) return static_cast<std::uint64_t>(value);
        if (value < 0 && value >= -9223372036854775808.0) return static_cast<std::int64_t>(value);
    }
    return value;
}

namespace {

// The raw member of a record: null for a float that is not finite.
Json stored(char encoding, double value) {
    if (encoding != 'f') return number(value);
    return std::isfinite(value) ? Json(value) : Json();
}
struct Limits {
    std::size_t width;
    std::int64_t low;
    double high;
};
Limits limits_of(char encoding) {
    switch (encoding) {
        case 'B': return {1, 0, 255};
        case 'H': return {2, 0, 65535};
        case 'h': return {2, -32768, 32767};
        case 'I': return {4, 0, 4294967295};
        case 'i': return {4, INT32_MIN, 2147483647};
        default: return {4, 0, 3.402823466e38};
    }
}

}  // namespace

double BiosDecoder::read(char encoding, std::size_t at) const {
    switch (encoding) {
        case 'B': return image_.span(at, 1)[0];
        case 'H': return image_.word(at);
        case 'h': return image_.signed_word(at);
        case 'I': return image_.dword(at);
        case 'i': return image_.signed_dword(at);
        default: return image_.real(at);
    }
}

Json& BiosDecoder::add(const Field& field) {
    const std::vector<std::size_t> offsets = field.offsets.empty() ? std::vector{field.at} : field.offsets;
    std::vector<double> values;
    for (const std::size_t at : offsets) values.push_back(read(field.encoding, at));
    const double raw = field.copies_agree ? values.front() : read(field.encoding, field.at);
    const auto bits = [&](double value) { return static_cast<std::uint32_t>(value) & field.mask; };
    bool editable = field.editable;
    std::string reason = field.reason;
    if (field.copies_agree && !std::all_of(values.begin(), values.end(), [&](double value) {
            return field.mask ? bits(value) == bits(raw) : value == raw;
        })) {
        editable = false;
        reason = "compound field encodings disagree";
    }
    Json current;
    if (!std::isfinite(raw)) {
        editable = false;
        reason = "nonfinite encoding";
    } else {
        current = field.mask ? Json(bits(raw) != 0) : number(raw / field.scale);
    }
    const Limits limits = limits_of(field.encoding);
    Json raw_values = Json::array();
    for (const double value : values) raw_values.push_back(stored(field.encoding, value));

    Json record = field.details;
    record.update({{"key", field.key},
                   {"label", field.label},
                   {"group", field.group},
                   {"units", field.units},
                   {"current", current},
                   {"minimum", field.minimum.is_null() ? Json(limits.low) : field.minimum},
                   {"maximum", field.maximum.is_null() ? Json(limits.high / field.scale) : field.maximum},
                   {"capability", editable ? "editable" : "read-only"},
                   {"reason", reason},
                   {"offsets", offsets},
                   {"width", limits.width},
                   {"encoding", std::string(1, field.encoding)},
                   {"scale", field.scale},
                   {"mask", field.mask ? Json(field.mask) : Json()},
                   {"raw", stored(field.encoding, raw)},
                   {"raw_values", raw_values},
                   {"evidence", {{"layout", kSource}, {"runtime_effect", "unverified"}}}});
    fields_.push_back(std::move(record));
    return fields_.back();
}

BiosTable BiosDecoder::table(const std::string& name, std::size_t offset, const std::vector<TableShape>& shapes,
                             std::optional<std::uint32_t> owner) {
    const BiosTable found = image_.table(name, 'P', offset, shapes, owner);
    tables_.push_back({{"name", name},
                       {"offset", found.offset},
                       {"size", found.size},
                       {"version", found.shape.version},
                       {"header_size", found.shape.header_size},
                       {"stride", found.shape.stride},
                       {"count", found.count},
                       {"object_id", found.object_id ? Json(*found.object_id) : Json()}});
    return found;
}

Json BiosDecoder::report() {
    group("power", [&] { power(); });
    group("clocks", [&] { clocks(); });
    group("factory", [&] { factory(); });
    group("thermal", [&] { thermal(); });
    group("perf_cf", [&] { perf(); });
    group("lpwr", [&] { lpwr(); });
    group("fans", [&] { fans(); });
    group("voltage", [&] { voltage(); });
    if (index_fields(fields_).size() != fields_.size()) bad_layout("duplicate field binding");

    Json images = Json::array(), tokens = Json::object();
    for (const PciImage& image : image_.images())
        images.push_back({{"start", image.start},
                          {"end", image.end()},
                          {"size", image.size},
                          {"header", image.header},
                          {"vendor", image.vendor},
                          {"device", image.device},
                          {"type", image.type},
                          {"last", image.last},
                          {"complete", image.complete},
                          {"magic", image.npds ? "NPDS" : "PCIR"}});
    for (const BitToken& token : image_.tokens()) {
        const auto id = static_cast<std::uint8_t>(token.id);
        const std::string name = id < 0x80 ? std::string(1, token.id)  // Latin-1 as UTF-8
                                           : std::string{static_cast<char>(0xC0 | id >> 6),
                                                         static_cast<char>(0x80 | (id & 0x3F))};
        tokens[name] = {{"version", token.version}, {"size", token.size}, {"offset", token.offset}};
    }
    char version[11];
    std::snprintf(version, sizeof(version), "%08x%02x", image_.version(), image_.oem_revision());
    const char* family = image_.has_objects() ? "blackwell" : "legacy-tables";
    return {{"schema_version", kSchema},
            {"byte_count", image_.bytes().size()},
            {"sha256", sha256(image_.bytes())},
            {"family", family},
            {"generation", family},
            {"identity",
             {{"vbios_version_raw", image_.version()},
              {"oem_revision", image_.oem_revision()},
              {"pci_vendor", image_.legacy().vendor},
              {"pci_device", image_.legacy().device}}},
            {"selector", {{"version", image_.version()}, {"oem", image_.oem_revision()}, {"hex", version}}},
            {"images", std::move(images)},
            {"tokens", std::move(tokens)},
            {"tables", std::move(tables_)},
            {"fields", std::move(fields_)},
            {"constraints", std::move(constraints_)},
            {"fan_policy_binding", std::move(fan_binding_)},
            {"diagnostics", std::move(diagnostics_)},
            {"source", kSource},
            {"preservation", "only selected typed bytes; archive hashes and every other byte remain unchanged"}};
}

Json inspect_bios(const Bytes& image) {
    const BiosImage parsed(image);
    return BiosDecoder(parsed).report();
}
void check_voltage_tables(const BiosImage& image) { BiosDecoder(image).voltage(); }

// ---- planning an edit -------------------------------------------------------------------------------------

FieldIndex index_fields(const Json& fields) {
    FieldIndex index;
    for (const Json& field : fields) index.emplace(field.at("key").get<std::string>(), &field);
    return index;
}

void check_constraints(const Json& constraints, const Values& values, const FieldIndex& fields, const Json& changed,
                       bool all_fans) {
    const auto any_changed = [&](const std::string& prefix) {
        for (const auto& change : changed.items())
            if (starts_with(change.key(), prefix)) return true;
        return false;
    };
    const bool fans = all_fans || any_changed("fan.") || any_changed("fan_curve.") || any_changed("fan_stop.");
    for (const Json& constraint : constraints) {
        const std::string kind = constraint.at("kind");
        const auto id = [&](const char* name) { return std::to_string(constraint.at(name).get<unsigned>()); };
        if (kind == "perf_cf") {
            const std::string prefix = "perf_cf." + id("controller") + ".";
            if (all_fans || !any_changed(prefix)) continue;
            if (!values.at("perf_cf_policy.0.enabled"))
                bad_layout("utilization controller changes require its policy to remain enabled");
            const double target = values.at(prefix + "target"), jump = values.at(prefix + "jump");
            if (!(0 < target && target < jump && jump <= 1))
                bad_layout("utilization target must remain below jump threshold, at most 100 percent");
            if (values.at(prefix + "hysteresis_up") <= 0 || values.at(prefix + "hysteresis_down") <= 0)
                bad_layout("utilization hysteresis counts must remain nonzero");
        } else if (!fans) {
            continue;
        } else if (kind == "fan_speed") {
            const std::string prefix = "fan." + id("channel") + ".";
            const double low = values.at(prefix + "rpm_minimum"), high = values.at(prefix + "rpm_maximum");
            const double speed = constraint.at("speed").get<double>();
            if (!(low <= speed && speed <= high))
                bad_layout("fan RPM limits must retain the linked speed-table value");
            if (!(low < high && values.at(prefix + "level_minimum") < values.at(prefix + "level_maximum")))
                bad_layout("fan minimum must remain strictly below maximum");
        } else if (kind == "fan_curve") {
            const auto points = [&](const std::string& role) {
                std::vector<double> found;
                for (const char* point : {".0.", ".1.", ".2."})
                    found.push_back(values.at("fan_curve." + id("policy") + point + role));
                return found;
            };
            const auto temperatures = points("temperature");
            if (!(0 <= temperatures[0] && temperatures[0] < temperatures[1] && temperatures[1] < temperatures[2] &&
                  temperatures[2] <= 110))
                bad_layout("fan curve temperatures must rise strictly from 0 to 110 C");
            for (const char* role : {"rpm", "level"}) {
                const auto curve = points(role);
                if (!std::is_sorted(curve.begin(), curve.end()))
                    bad_layout("fan curve RPM and level values must not fall");
                for (const Json& channel : constraint.at("channels")) {
                    const std::string prefix = "fan." + std::to_string(channel.get<unsigned>()) + "." + role;
                    if (values.at(prefix + "_minimum") > curve.front() || curve.back() > values.at(prefix + "_maximum"))
                        bad_layout("fan curve must remain inside every associated channel's limits");
                }
            }
        } else if (kind == "fan_stop") {
            const std::string prefix = "fan_stop." + id("policy") + ".";
            if (!any_changed(prefix) && fields.at(prefix + "low")->at("capability") != "editable") continue;
            const double low = values.at(prefix + "low"), high = values.at(prefix + "high");
            if (!(0 < low && low < high && high <= 110))
                bad_layout("fan-stop temperature pair must rise strictly from above 0 to at most 110 C");
        }
    }
}

namespace {

struct Write {
    std::uint8_t byte;
    std::set<std::string> keys;
};
using Writes = std::map<std::size_t, Write>;

bool marked(const Json& field, const char* name) { return member(field, name) == true; }

double double_of(const Json& value) {
    if (value.is_boolean()) return value.get<bool>();
    return value.is_number() ? value.get<double>() : std::numeric_limits<double>::quiet_NaN();
}

Bytes encode(char encoding, std::size_t width, double value) {
    Bytes bytes(4);
    if (encoding == 'f') put_f32(bytes, 0, static_cast<float>(value));
    else put32(bytes, 0, static_cast<std::uint32_t>(static_cast<std::int64_t>(value)));
    bytes.resize(width);
    return bytes;
}

// The value's encoding, after every bound and precision check.
double encoded_value(const std::string& key, const Json& field, const Json& value) {
    const double displayed = double_of(value), raw = displayed * field.at("scale").get<double>();
    if (!is_number(value) || !(double_of(field.at("minimum")) <= displayed) ||
        !(displayed <= double_of(field.at("maximum"))))
        fail(key + " is outside its encoding bounds");
    const bool whole = displayed == std::floor(displayed);
    require(whole || !(marked(field, "factory_effective") || marked(field, "factory_rated")),
            "factory clocks must be whole MHz");
    require(whole || !marked(field, "whole_uv"), "voltage constants must be whole microvolts");
    if (field.at("encoding") == "f") {
        if (static_cast<double>(static_cast<float>(raw)) != raw)
            fail(key + " cannot exactly represent the requested float32 value");
    } else if (raw != std::floor(raw)) {
        fail(key + " cannot represent the requested precision");
    }
    return raw;
}

// The DIFR flags share one word, so edits to several of them are merged. True
// when every pending write of that word is such an edit of another flag.
bool merges(const std::string& key, const Json& field, const Write& pending, const FieldIndex& fields) {
    return starts_with(key, "lpwr.difr.") &&
           std::all_of(pending.keys.begin(), pending.keys.end(), [&](const std::string& other) {
               const Json& previous = *fields.at(other);
               return starts_with(other, "lpwr.difr.") && previous.at("offsets") == field.at("offsets") &&
                      !(previous.at("mask").get<std::uint32_t>() & field.at("mask").get<std::uint32_t>());
           });
}

void plan_field(const std::string& key, const Json& value, const FieldIndex& fields, Writes& writes) {
    const auto found = fields.find(key);
    if (found == fields.end()) fail("unknown field " + key);
    const Json& field = *found->second;
    if (field.at("capability") != "editable") fail(key + " is read-only: " + field.at("reason").get<std::string>());
    const char encoding = field.at("encoding").get_ref<const std::string&>()[0];
    const std::size_t width = field.at("width");
    const auto write = [&](std::size_t at, const Bytes& bytes) {
        for (std::size_t i = 0; i < bytes.size(); ++i) {
            Write& target = writes.emplace(at + i, Write{bytes[i], {}}).first->second;
            require(target.byte == bytes[i], "conflicting overlapping selected fields");
            target.keys.insert(key);
        }
    };

    if (!field.at("mask").is_null()) {
        if (!value.is_boolean()) fail(key + " requires a boolean");
        if (marked(field, "disable_only") && value == true && field.at("current") != true)
            fail("enabling an initially disabled idle-power entry is unverified");
        const auto mask = field.at("mask").get<std::uint32_t>();
        for (std::size_t i = 0; i < field.at("offsets").size(); ++i) {
            const std::size_t at = field.at("offsets")[i];
            Bytes bytes = encode(encoding, width, field.at("raw_values")[i].get<double>());
            const auto apply = [&] {
                for (std::size_t j = 0; j < width; ++j) {
                    const auto part = static_cast<std::uint8_t>(mask >> (8 * j));
                    bytes[j] = static_cast<std::uint8_t>(value == true ? bytes[j] | part : bytes[j] & ~part);
                }
            };
            const auto pending = writes.find(at);
            if (pending != writes.end() && merges(key, field, pending->second, fields)) {
                const auto keys = pending->second.keys;
                for (std::size_t j = 0; j < width; ++j)
                    if (const auto byte = writes.find(at + j); byte != writes.end()) bytes[j] = byte->second.byte;
                apply();
                for (std::size_t j = 0; j < width; ++j) writes[at + j] = {bytes[j], keys};
            } else {
                apply();
            }
            write(at, bytes);
        }
        return;
    }
    const double raw = encoded_value(key, field, value);
    if (const bool effective = marked(field, "factory_effective"); effective || marked(field, "factory_rated")) {
        // The record holds its own enable flag; a zero offset is stored as disabled.
        if (value == field.at("current")) return;
        write(field.at("factory_flag_offset"), {static_cast<std::uint8_t>(!effective || raw != 0)});
    }
    for (const Json& at : field.at("offsets")) write(at, encode(encoding, width, raw));
}

void check_ranges(const Json& changes, const FieldIndex& fields, const Values& proposed) {
    for (const auto& change : changes.items()) {
        const Json& range = member(*fields.at(change.key()), "range_group");
        if (range.is_null()) continue;
        std::vector<double> ordered;
        for (const char* role : {"minimum", "default", "maximum"})
            for (const auto& [key, field] : fields)
                if (member(*field, "range_group") == range && ends_with(key, role)) ordered.push_back(proposed.at(key));
        if (!std::is_sorted(ordered.begin(), ordered.end()))
            fail(range.get<std::string>() + " requires minimum <= default <= maximum");
    }
}

// The edited image must decode to exactly the requested values, still editable.
void check_result(const Json& changes, const FieldIndex& before, const FieldIndex& after) {
    bool voltage = false;
    for (const auto& change : changes.items()) {
        const auto found = after.find(change.key());
        if (found == after.end() || found->second->at("current") != change.value())
            bad_layout(change.key() + " did not survive independent reparse");
        if (found->second->at("capability") != "editable" && !marked(*before.at(change.key()), "disable_only"))
            bad_layout(change.key() + " would invalidate its structural or semantic capability");
        voltage |= starts_with(change.key(), "voltage.");
    }
    if (!voltage) return;
    for (const auto& [key, field] : after) {
        const auto old = before.find(key);
        if (!ends_with(key, ".VMIN") || old == before.end()) continue;
        const Json& floor = member(*field, "rel_lowest_uv");
        const Json& old_floor = member(*old->second, "rel_lowest_uv");
        const Json& vmin = field->at("current");
        if (!floor.is_null() && !old_floor.is_null() && !vmin.is_null() && floor < old_floor && vmin > floor)
            bad_layout("evaluated VMIN would cross the complete REL chain's lower bound");
    }
}

}  // namespace

Json plan_bios_edit(const Bytes& image, const Json& changes) {
    require(changes.is_object() && !changes.empty(), "changes must be a nonempty field/value mapping");
    const Json report = inspect_bios(image);
    const FieldIndex fields = index_fields(report.at("fields"));
    Values proposed;
    for (const auto& [key, field] : fields) proposed[key] = double_of(field->at("current"));
    Writes writes;
    for (const auto& change : changes.items()) {
        plan_field(change.key(), change.value(), fields, writes);
        proposed[change.key()] = double_of(change.value());
    }
    check_ranges(changes, fields, proposed);
    check_constraints(report.at("constraints"), proposed, fields, changes);

    // One patch per contiguous run of bytes that really change, so unchanged
    // bytes of a value do not use up override capacity.
    struct Patch {
        std::size_t offset;
        Bytes before, after;
        std::set<std::string> keys;
    };
    std::vector<Patch> runs;
    Bytes result = image;
    std::size_t changed = 0;
    for (const auto& [at, write] : writes) {
        if (image[at] == write.byte) continue;
        if (runs.empty() || runs.back().offset + runs.back().before.size() != at) runs.push_back({at, {}, {}, {}});
        runs.back().before.push_back(image[at]);
        runs.back().after.push_back(write.byte);
        runs.back().keys.insert(write.keys.begin(), write.keys.end());
        result[at] = write.byte;
        ++changed;
    }
    Json patches = Json::array();
    for (const Patch& run : runs)
        patches.push_back({{"offset", run.offset},
                           {"before", hex(run.before)},
                           {"after", hex(run.after)},
                           {"field_keys", run.keys}});

    const Json after = inspect_bios(result);
    const FieldIndex after_fields = index_fields(after.at("fields"));
    check_result(changes, fields, after_fields);
    Json selected = Json::array();
    for (const auto& change : changes.items()) selected.push_back(*after_fields.at(change.key()));
    return {{"schema_version", kSchema},
            {"baseline_sha256", report.at("sha256")},
            {"expected_sha256", after.at("sha256")},
            {"byte_count", image.size()},
            {"changed_byte_count", changed},
            {"selector", report.at("selector")},
            {"patches", std::move(patches)},
            {"changes", changes},
            {"fields", std::move(selected)},
            {"preservation_verified", true},
            {"runtime_effect", "requires driver restart and separate exact readback"}};
}

bool same_bios_plan(const Json& a, const Json& b) {
    const auto by_key = [](Json plan) {
        if (member(plan, "fields").is_array())
            std::stable_sort(plan["fields"].begin(), plan["fields"].end(),
                             [](const Json& x, const Json& y) { return member(x, "key") < member(y, "key"); });
        return plan;
    };
    return same(by_key(a), by_key(b));
}

}  // namespace druta::ui::overrides
