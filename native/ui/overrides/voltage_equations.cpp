// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "voltage_equations.h"

#include <cmath>
#include <cstring>
#include <set>

namespace druta::ui::overrides {
namespace {

constexpr std::size_t kHeader = 0x408, kCapacity = 8192, kMaskAt = 4, kMaskBytes = 1024;
constexpr std::size_t kInfoStride = 0x70, kControlStride = 0x80;
constexpr std::size_t kInfoSize = kHeader + kCapacity * kInfoStride,
                      kControlSize = kHeader + kCapacity * kControlStride;
constexpr std::uint32_t kInfoCommand = 0x2080A0B5, kControlCommand = 0x2080A0B6;
constexpr std::uint32_t kInfoExport = 0x8D49471C, kControlExport = 0x4C75C9FE;
static_assert(kInfoSize == 0xE0408 && kControlSize == 0x100408);
constexpr int kNoEquation = 0xFFFF, kMicrovolts = 2;  // a row's next link and output type
constexpr std::int64_t kInt32Max = INT32_MAX;

struct Kind {
    const char* name;  // the contract's "kind"; constants have none
    const char* adjective;
    const char* plural;
};
const Kind& kind_of(EquationEdit edit) {
    static constexpr Kind kinds[]{{nullptr, "constant", "constants"},
                                  {"upper_clamps", "upper-clamp", "upper clamps"},
                                  {"voltage_bounds", "voltage-bound", "voltage bounds"}};
    return kinds[static_cast<int>(edit)];
}

struct Definitions {
    Bytes info, control;
    bool has(std::int64_t index) const {
        return info[kMaskAt + static_cast<std::size_t>(index) / 8] >> (index % 8) & 1;
    }
};
Definitions decode(const Json& observation) {
    require(has_exactly(observation, {"schema", "identity", "stable_reads", "info_hex", "control_hex"}),
            "Malformed VFE equation observation");
    require(integer_in(observation["schema"], 1, 1), "Unknown VFE equation observation schema");
    require(integer_in(observation["stable_reads"], 2, 2), "Two stable fresh VFE equation reads are required");
    check_identity(observation["identity"], "VFE equation observation");
    Definitions loaded{unhex(observation["info_hex"], kInfoSize), unhex(observation["control_hex"], kControlSize)};
    require(loaded.info[0] == loaded.control[0] &&
                std::memcmp(&loaded.info[kMaskAt], &loaded.control[kMaskAt], kMaskBytes) == 0,
            "VFE equation group or INFO/CONTROL inventories disagree", Fault::malformed);
    return loaded;
}

// Microvolts are stored as float32, so a value the format would round is refused.
void check_uv(const Json& value, std::int64_t low, const char* message) {
    require(integer_in(value, low, kInt32Max), message);
    const auto uv = value.get<std::int64_t>();
    require(static_cast<double>(static_cast<float>(uv)) == static_cast<double>(uv),
            "A VFE voltage is not exactly representable as float32 microvolts");
}
Json loaded_uv(float value, std::int64_t low, const char* message) {
    require(std::isfinite(value) && std::trunc(value) == value && std::fabs(value) <= 2147483648.0f, message);
    Json uv = static_cast<std::int64_t>(value);
    check_uv(uv, low, message);
    return uv;
}

// One polynomial descriptor: {"type": 1 literal float bits, 2 variable or 3 equation, "value"}.
void check_term(const Json& term) {
    require(has_exactly(term, {"type", "value"}), "Malformed VFE polynomial descriptor");
    require(integer_in(term["type"], 1, 3), "Unrecognized VFE polynomial descriptor type");
    static constexpr std::int64_t highest[]{0xFFFFFFFF, 254, kCapacity - 1};
    const int type = term["type"].get<int>();
    require(integer_in(term["value"], 0, highest[type - 1]),
            "VFE polynomial descriptor value exceeds its understood range");
    if (type != 1) return;
    const auto bits = term["value"].get<std::uint32_t>();
    float literal;
    std::memcpy(&literal, &bits, sizeof(literal));
    require(std::isfinite(literal), "VFE polynomial literal is not finite");
}
bool counts_understood(std::size_t variables, std::size_t coefficients) {
    static constexpr std::size_t expected[]{3, 6, 10};
    return variables >= 1 && variables <= 3 && coefficients == expected[variables - 1];
}
Json loaded_terms(const Definitions& loaded, std::int64_t index, std::size_t at, std::size_t count) {
    Json terms = Json::array();
    for (std::size_t i = 0; i < count; ++i, at += 8) {
        const int type = loaded.control[at];
        Json term{{"type", type},
                  {"value", type == 1 ? u32(loaded.control, at + 4)
                            : type == 2 ? loaded.control[at + 4] : u16(loaded.control, at + 4)}};
        check_term(term);
        const auto value = term["value"].get<std::int64_t>();
        require(type != 3 || (value != index && loaded.has(value)),
                "VFE polynomial term references its own or an absent equation");
        terms.push_back(std::move(term));
    }
    return terms;
}

Json row_of(EquationEdit edit, const Definitions& loaded, const Json& wanted) {
    require(integer_in(wanted, 0, kCapacity - 1), "VFE equation index is outside the understood inventory");
    const auto index = wanted.get<std::int64_t>();
    require(loaded.has(index), "Selected VFE equation is absent from the current inventory");
    const std::size_t info = kHeader + static_cast<std::size_t>(index) * kInfoStride;
    const std::size_t control = kHeader + static_cast<std::size_t>(index) * kControlStride;
    const bool constant = edit == EquationEdit::constant;
    const int type = constant ? 3 : 6;
    require(loaded.info[info] == type && loaded.info[info + 0x6C] == type && loaded.control[control] == type &&
                loaded.control[control + 0x7C] == type,
            constant ? "Selected VFE equation is not an understood type3 constant"
                     : "Selected VFE equation is not an understood type6 upper clamp");
    require(loaded.info[info + 0x6E] == kMicrovolts, constant ? "Selected VFE equation output is not microvolts"
                                                              : "Selected VFE clamp output is not microvolts");
    const int next = u16(loaded.info, info + 2);
    Json row{
        {"index", index}, {"next_index", next}, {"variable", loaded.info[info + 0x6D]}, {"output_type", kMicrovolts}};
    const float low = f32(loaded.control, control + 4), high = f32(loaded.control, control + 8);
    if (constant) {
        const float value = f32(loaded.control, control + 0x10);
        require(low == high && low == value && f32(loaded.control, control + 0x14) == 0 &&
                    f32(loaded.control, control + 0x18) == 0,
                "Selected VFE equation does not have equal constant bounds and zero higher coefficients");
        row["value_uv"] = loaded_uv(value, INT32_MIN, "Selected VFE constant is not whole microvolts");
        return row;
    }
    row["lower_uv"] = loaded_uv(low, 0, "VFE voltage clamp bounds must be finite whole microvolts");
    row["upper_uv"] = loaded_uv(high, 1, "VFE voltage clamp bounds must be finite whole microvolts");
    require(low <= high, "VFE upper clamp is below its lower bound");
    const std::size_t variables = loaded.control[control + 0x78], coefficients = loaded.control[control + 0x79];
    require(counts_understood(variables, coefficients),
            "VFE polynomial variable/coefficient counts are not understood");
    require(next == kNoEquation || (next < static_cast<int>(kCapacity) && next != index && loaded.has(next)),
            "VFE clamp links to its own or an absent equation");
    row["variables"] = loaded_terms(loaded, index, control + 0x10, variables);
    row["coefficients"] = loaded_terms(loaded, index, control + 0x28, coefficients);
    return row;
}

bool selection_fields(EquationEdit edit, const Json& row) {
    if (edit == EquationEdit::constant)
        return has_exactly(row, {"index", "before_uv", "after_uv", "next_index", "variable", "output_type"});
    const bool bounds = edit == EquationEdit::voltage_bounds;
    return row.is_object() && row.contains("after_lower_uv") == bounds && row.size() == (bounds ? 10u : 9u) &&
           row.contains("index") && row.contains("lower_uv") && row.contains("before_uv") && row.contains("after_uv") &&
           row.contains("next_index") && row.contains("variable") && row.contains("output_type") &&
           row.contains("variables") && row.contains("coefficients");
}
void check_selections(EquationEdit edit, const Json& selections) {
    const Kind& kind = kind_of(edit);
    if (!selections.is_object()) fail(std::string("Malformed selected VFE ") + kind.plural);
    std::set<std::int64_t> seen;
    for (const auto& [key, row] : selections.items()) {
        if (key.empty() || !selection_fields(edit, row))
            fail(std::string("Malformed selected VFE ") + kind.adjective + " binding");
        require(integer_in(row["index"], 0, kCapacity - 1), "Invalid selected VFE equation index");
        require(seen.insert(row["index"].get<std::int64_t>()).second,
                "Multiple selected keys alias the same VFE equation");
        if (edit == EquationEdit::constant) {
            for (const char* name : {"before_uv", "after_uv"})
                check_uv(row[name], INT32_MIN, "VFE constant requires whole signed-32-bit microvolts");
        } else {
            constexpr const char* whole = "VFE voltage clamp requires whole nonnegative microvolts";
            check_uv(row["lower_uv"], 0, whole);
            check_uv(row["before_uv"], 1, whole);
            check_uv(row["after_uv"], 1, whole);
            const auto lower = row["lower_uv"].get<std::int64_t>(), after = row["after_uv"].get<std::int64_t>();
            require(row["before_uv"].get<std::int64_t>() >= lower,
                    "Selected VFE upper clamp is below its preserved lower bound");
            if (edit == EquationEdit::voltage_bounds) {
                check_uv(row["after_lower_uv"], 0, whole);
                require(row["after_lower_uv"].get<std::int64_t>() <= after,
                        "Selected VFE upper bound is below its new lower bound");
            } else {
                require(after >= lower, "Selected VFE upper clamp is below its preserved lower bound");
            }
            require(row["variables"].is_array() && row["coefficients"].is_array() &&
                        counts_understood(row["variables"].size(), row["coefficients"].size()),
                    "VFE polynomial variable/coefficient counts are not understood");
            for (const char* name : {"variables", "coefficients"})
                for (const Json& term : row[name]) check_term(term);
        }
        require(integer_in(row["next_index"], 0, kNoEquation), "Invalid selected VFE next-equation index");
        require(integer_in(row["next_index"], 0, kCapacity - 1) || row["next_index"] == kNoEquation,
                "Selected VFE next-equation index exceeds capacity");
        require(integer_in(row["variable"], 0, 255), "Invalid selected VFE variable index");
        require(integer_in(row["output_type"], kMicrovolts, kMicrovolts), "Selected VFE output must be microvolts");
    }
}

Bytes definitions(dc_gpu* gpu, const Json& identity, std::uint32_t interface_id, std::uint32_t command,
                  std::size_t size, const Bytes* request = nullptr) {
    require(dc_nvapi_interface_present(gpu, interface_id), "VFE equation GET export is unavailable",
            Fault::unsupported);
    return rm_get(gpu, identity, command, size, "VFE equation", request);
}
Json sample(dc_gpu* gpu) {
    const Json identity = binding(gpu);
    const Bytes info = definitions(gpu, identity, kInfoExport, kInfoCommand, kInfoSize);
    Bytes request(kControlSize);  // the rows to return: all that INFO lists
    std::memcpy(&request[kMaskAt], &info[kMaskAt], kMaskBytes);
    const Bytes control = definitions(gpu, identity, kControlExport, kControlCommand, kControlSize, &request);
    require(same(binding(gpu), identity), "VFE equation target changed between getters", Fault::identity);
    Json observation{{"schema", 1},
                     {"stable_reads", 2},
                     {"identity", identity},
                     {"info_hex", hex(info)},
                     {"control_hex", hex(control)}};
    decode(observation);
    return observation;
}

}  // namespace

void check_identity(const Json& identity, const char* subject) {
    const std::string name = subject;
    if (!has_exactly(identity, {"slot", "architecture", "device_id", "subsystem_id"}))
        fail(name + " needs an exact paired adapter identity");
    std::uint32_t domain = 0, bus = 0, device = 0, function = 0;
    const std::string slot = identity["slot"].is_string() ? identity["slot"].get<std::string>() : "";
    if (slot.find('\0') != std::string::npos ||
        dc_parse_slot(slot.c_str(), &domain, &bus, &device, &function) != DC_OK || domain != 0 || bus > 255 ||
        device > 31 || function > 7)
        fail(name + " has an invalid PCI address");
    if (!integer_in(identity["architecture"], 0, UINT32_MAX) || !integer_in(identity["device_id"], 0, 0xFFFF) ||
        !integer_in(identity["subsystem_id"], 0, UINT32_MAX))
        fail(name + " has an invalid adapter identity");
    if (!integer_in(identity["architecture"], 4, 10)) fail(name + " needs a supported modern architecture");
}

Json with_retry(dc_gpu* gpu, const std::function<Json()>& once, bool any_fault, void (*recover)(dc_gpu*)) {
    GpuLock lock(gpu);
    try {
        return once();
    } catch (const Error& error) {
        if (error.fault != Fault::transient && !any_fault) throw;
    }
    if (recover) recover(gpu);
    return once();
}
Json two_samples(const std::function<Json()>& once, const char* changed, Json (*canonical)(const Json&)) {
    const Json first = once();
    Json second = once();
    require(canonical ? same(canonical(first), canonical(second)) : same(first, second), changed, Fault::transient);
    return second;
}

Json read_equations(dc_gpu* gpu) {
    return with_retry(
        gpu,
        [gpu] {
            return two_samples([gpu] { return sample(gpu); }, "VFE equation definitions changed between fresh reads");
        },
        false, [](dc_gpu* stale) { dc_rm_transport_reset(stale, DC_TRANSPORT_POWER); });
}
void check_equations(const Json& observation) { decode(observation); }

Json equation_row(EquationEdit edit, const Json& observation, const Json& index) {
    return row_of(edit, decode(observation), index);
}

Json project_equations(EquationEdit edit, const Json& observation, const Json& selections) {
    check_selections(edit, selections);
    const Definitions loaded = decode(observation);
    Bytes after = loaded.control;
    for (const Json& row : selections) {
        Json expected = row;
        for (const char* name : {"before_uv", "after_uv", "after_lower_uv"}) expected.erase(name);
        expected[edit == EquationEdit::constant ? "value_uv" : "upper_uv"] = row["before_uv"];
        if (!same(row_of(edit, loaded, row["index"]), expected))
            fail(std::string("Selected VFE ") + kind_of(edit).plural + " do not match their current ROM binding");
        const std::size_t at = kHeader + row["index"].get<std::size_t>() * kControlStride;
        const float value = row["after_uv"].get<float>();
        put_f32(after, at + 8, value);
        if (edit == EquationEdit::constant) {
            const auto next = row["next_index"].get<int>();
            require(next == kNoEquation || loaded.has(next), "Selected VFE constant links to an absent equation");
            put_f32(after, at + 4, value);
            put_f32(after, at + 0x10, value);
        } else if (edit == EquationEdit::voltage_bounds) {
            put_f32(after, at + 4, row["after_lower_uv"].get<float>());
        }
    }
    Json result = observation;
    result["control_hex"] = hex(after);
    return result;
}

Json equation_contract(EquationEdit edit, const Json& observation, const Json& selections) {
    check_selections(edit, selections);
    if (selections.empty()) return Json::object();
    Json contract{{"schema", 1},
                  {"selected", selections},
                  {"before", observation},
                  {"after", project_equations(edit, observation, selections)}};
    if (kind_of(edit).name) contract["kind"] = kind_of(edit).name;
    return contract;
}

void check_equation_contract(EquationEdit edit, const Json& selections, const Json& saved) {
    const Kind& kind = kind_of(edit);
    check_selections(edit, selections);
    if (selections.empty() && saved.is_object() && saved.empty()) return;
    if (!(kind.name ? has_exactly(saved, {"schema", "kind", "selected", "before", "after"})
                    : has_exactly(saved, {"schema", "selected", "before", "after"})))
        fail(std::string("Malformed VFE ") + kind.adjective + " contract");
    if (!integer_in(saved["schema"], 1, 1) || (kind.name && saved["kind"] != kind.name) || selections.empty())
        fail(std::string("Unknown or empty VFE ") + kind.adjective + " contract");
    if (!same(selections, saved["selected"]))
        fail(std::string("Selected VFE ") + kind.plural + " disagree with the saved contract");
    if (!same(project_equations(edit, saved["before"], selections), saved["after"]))
        fail(std::string("Saved VFE ") + kind.adjective +
             " projection does not preserve all unselected definition bytes");
}

std::vector<std::string> verify_equations(EquationEdit edit, const Json& observation, const Json& saved, bool restore) {
    if (saved.is_object() && saved.empty()) return {};
    check_equation_contract(edit, member(saved, "selected"), saved);
    decode(observation);
    if (!same(observation, saved[restore ? "before" : "after"]))
        fail(std::string("Loaded VFE ") + kind_of(edit).plural + " or preserved peers differ from the exact request");
    std::vector<std::string> keys;
    for (const auto& item : saved["selected"].items()) keys.push_back(item.key());
    return keys;
}

}  // namespace druta::ui::overrides
