// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "editor.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <set>

#include "bios_fields.h"
#include "driver_flags.h"
#include "idle_power.h"
#include "model_inputs.h"
#include "power.h"
#include "registry.h"
#include "translations.h"
#include "voltage_requests.h"

namespace druta::ui::overrides {
namespace {

// ---- words -------------------------------------------------------------------------------------------------

// The translated printf format with its arguments.
std::string text(const char* english, ...) {
    const char* format = tr(english);
    va_list arguments, again;
    va_start(arguments, english);
    va_copy(again, arguments);
    std::string out(static_cast<std::size_t>(std::max(0, std::vsnprintf(nullptr, 0, format, arguments))), '\0');
    std::vsnprintf(out.data(), out.size() + 1, format, again);
    va_end(again);
    va_end(arguments);
    return out;
}
std::string joined(const std::vector<std::string>& parts, const char* separator) {
    std::string out;
    for (const std::string& part : parts) out += (out.empty() ? "" : separator) + part;
    return out;
}
// The fewest decimals that read back as the same number. std::to_chars would add 100 KB of tables.
std::string digits(double value) {
    char out[400];
    if (!std::isfinite(value)) return "?";
    for (int decimals = 0; decimals <= 60; ++decimals) {
        std::snprintf(out, sizeof(out), "%.*f", decimals, value == 0 ? 0.0 : value);
        if (std::strtod(out, nullptr) == value) break;
    }
    return out;
}
std::string digits(const Json& value, double factor = 1) {
    return value.is_number() ? digits(value.get<double>() / factor) : tr("unavailable");
}
const char* switched(const Json& on) {
    return !on.is_boolean() ? tr("unavailable") : on == true ? tr("enabled") : tr("disabled");
}

struct Unit {
    const char *stored, *shown;
};
constexpr Unit kThousands[] = {{"mW", "W"}, {"mA", "A"}, {"uV", "mV"}, {"kHz", "MHz"}};
double factor_of(std::string& unit) {
    for (const Unit& one : kThousands)
        if (unit == one.stored) {
            unit = one.shown;
            return 1000;
        }
    return 1;
}

bool starts_with(const std::string& value, const char* prefix) { return value.rfind(prefix, 0) == 0; }
std::string string_of(const Json& value) { return value.is_string() ? value.get<std::string>() : std::string(); }

const char* part_name(Part part) {
    switch (part) {
        case Part::receipt: return tr("Saved undo");
        case Part::bios: return tr("BIOS fields");
        case Part::weights: return tr("Power relationship weights");
        case Part::model_inputs: return tr("Model inputs");
        case Part::driver_flags: return tr("Driver flags");
        case Part::all_pstates: return tr("All-P-state editability");
        case Part::clock_vf: return tr("VF policy flags");
        case Part::startup: return tr("Startup REL adjustment");
        default: return "";
    }
}

// What the user must know about particular fields, shown beside them.
struct Detail {
    const char *prefix, *text;
};
constexpr Detail kDetails[] = {
    {"lpwr.difr.",
     "Disable a captured enabled DIFR entry or its selected subfeatures in a separate registry transaction. Apply and "
     "Restore check the loaded P-state routing, configured controller support and state masks. An unsupported "
     "controller has an unavailable mask, not a zero mask. Physical residency and power savings are unmeasured."},
    {"lpwr.gr_pg.",
     "Disable a captured enabled GR power-gating entry in a separate transaction. Apply and Restore verify configured "
     "P-state eligibility and the predicted low-power controller changes. A qualified removal of the last shared "
     "auxiliary contributor also verifies its available readbacks. Preview admits understood dependency transitions "
     "and verifies the predicted related readbacks. Physical residency and power savings are unmeasured."},
    {"power_relationship.",
     "Persistent BIOS registry override; apply refreshes the GPU driver. Weights use steps of 1/4096 "
     "(0.000244140625); 1 is nominal. The configured relationship weight is verified in loaded driver INFO. This does "
     "not establish an active vote or physical enforcement."},
    {"flag.perf_limits.cache",
     "Reuse cached performance-limit calculations. Disabling this forces recalculation. The active flag and other "
     "decoded flags are checked after a GPU restart."},
    {"flag.perf_limits.skip_updates",
     "Suppress host-initiated performance-limit updates. Firmware enforcement effects remain unverified. The active "
     "flag and other decoded flags are checked after a GPU restart."},
    {"pstate.",
     "Enable the driver override for supported non-P0 clock domains. Clearing it removes the override and checks that "
     "driver-default editability is disabled. This does not set an offset; individual state setters require separate "
     "validation. GPU restart required."},
    {"clockvf.",
     "Change the driver's VF policy after a GPU restart. Disabling either check also changes a derived VF processing "
     "mode. This does not write a curve or request a voltage. The selected flags and other returned configuration "
     "fields are verified after apply and undo."},
    {"startup.",
     "Set the affected rails' REL offset during GPU startup. Other captured rail requests and boost are checked after "
     "replay. Undo restores the previous registry setting and verifies the original requests. If the driver cannot "
     "restore a captured runtime offset, Druta reports recovery required."},
};
std::string detail_of(const std::string& key, const Json& record) {
    if (starts_with(key, "registry.")) {
        std::string out = text("Raw hardware: %s; driver fallback: %s. This changes a software model input; hardware "
                               "fuses remain unchanged.",
                               digits(member(record, "raw_hardware")).c_str(), digits(member(record, "default")).c_str());
        if (is_iddq_value(key.substr(key.find('.') + 1)))
            out += std::string(" ") + tr("IDDQ uses raw model integers; physical units are unresolved. Changing an IDDQ "
                                         "input may also change calculated voltage limits on linked rails.");
        return out;
    }
    for (const Detail& one : kDetails)
        if (starts_with(key, one.prefix)) return tr(one.text);
    return tr(string_of(member(record, "detail")).c_str());
}

// ---- fields of the driver's registry values ------------------------------------------------------------------

struct FlagField {
    Part part;
    const RegistryFlagGroup* group;
    const char *prefix, *name, *member, *label;
};
const FlagField kFlagFields[] = {
    {Part::driver_flags, &perf_limit_flags, "flag.", "perf_limits.cache", "cache_enabled",
     "Cache limit-conversion results"},
    {Part::driver_flags, &perf_limit_flags, "flag.", "perf_limits.skip_updates", "skip_updates",
     "Skip driver performance-limit updates"},
    {Part::all_pstates, &all_pstate_flags, "pstate.", "pstates.all_editable", "enabled",
     "Expose all-P-state overclocking editability"},
    {Part::clock_vf, &clock_vf_flags, "clockvf.", "clock_vf.monotonicity", "vf_monotonicity_enforced",
     "Enforce VF curve monotonicity"},
    {Part::clock_vf, &clock_vf_flags, "clockvf.", "clock_vf.smoothening", "vf_smoothening_enforced",
     "Enforce VF curve smoothing"},
};
constexpr const char *kModelGroup = "Silicon model inputs", *kDriverGroup = "Driver behavior";

// Where a field's change goes in the edit. Every other field is a BIOS field, sent by its whole key.
struct Route {
    const char *prefix, *group;
};
constexpr Route kRoutes[] = {{"registry.", "named_changes"},
                             {"flag.", "flag_changes"},
                             {"pstate.", "pstate_changes"},
                             {"clockvf.", "clock_vf_changes"},
                             {"startup.", "startup_changes"}};

// A field is editable when its own contract accepts the state it is in.
void qualify(Json& record, bool acceptable, const char* why_not, const std::function<void()>& contract) {
    std::string reason = acceptable ? "" : why_not;
    if (acceptable) {
        try {
            contract();
        } catch (const std::exception& error) {
            reason = *error.what() ? error.what() : why_not;
            acceptable = false;
        }
    }
    record["capability"] = acceptable ? "editable" : "read-only";
    record["reason"] = reason;
}

Json model_record(const Json& input, const Json& vfe) {
    const std::string name = string_of(member(input, "registry_name"));
    const Json& active = member(input, "active");
    Json record = {{"key", "registry." + name},
                   {"label", member(input, "label")},
                   {"units", "model value"},
                   {"current", active},
                   {"minimum", member(input, "minimum")},
                   {"maximum", member(input, "maximum")},
                   {"raw_hardware", member(input, "raw_hardware")},
                   {"default", member(input, "default")}};
    const char* why_not = "A unique, ready unsigned model input is required.";
    qualify(record, is_model_value(name), why_not, [&] {
        try {
            model_input(vfe, name);
        } catch (const Error&) {
            fail(why_not);
        }
        if (is_iddq_value(name)) model_input_contract(vfe, {{name, active}});
    });
    return record;
}
Json flag_record(const FlagField& field, const Json& observation) {
    const Json& current = member(observation, field.member);
    Json record = {{"key", std::string(field.prefix) + field.name}, {"label", field.label}, {"units", "enabled"},
                   {"current", current}, {"mask", 1}};
    qualify(record, true, "This setting could not be decoded.", [&] {
        field.group->contract({{field.name, current}}, observation);
        require(current.is_boolean(), "This setting could not be decoded.");
    });
    return record;
}
Json startup_record(const Json& startup) {
    const Json &entry = member(startup, "registry"), &value = member(entry, "value");
    const bool set = same(member(entry, "type"), kDword) && integer_in(value, 1, 2);
    const Json current = set ? Json(value == startup_dword(true)) : Json();
    Json record = {{"key", std::string("startup.") + kStartupField}, {"label", "Startup REL adjustment"},
                   {"units", "selection"}, {"current", current}, {"mask", 1}};
    qualify(record, true, "This setting could not be decoded.",
            [&] { startup_contract(member(startup, "observation"), {{kStartupField, set && current == true}}); });
    return record;
}

// ---- one field and its draft -----------------------------------------------------------------------------------

EditorField make_field(Json record) {
    EditorField field;
    field.key = string_of(member(record, "key"));
    field.label = string_of(member(record, "label"));
    field.unit = string_of(member(record, "units"));
    field.reason = string_of(member(record, "reason"));
    field.factor = factor_of(field.unit);
    if (starts_with(field.key, "startup.")) {
        field.kind = EditorField::Kind::choice;
        field.choices = {{"Leave unchanged", nullptr},
                         {"Force -50 mV startup adjustment", true},
                         {"Suppress startup adjustment", false}};
    } else if (!member(record, "mask").is_null()) {
        field.kind = EditorField::Kind::flag;
    }
    const Json& current = member(record, "current");
    const bool usable = field.kind == EditorField::Kind::choice ||
                        (field.kind == EditorField::Kind::flag ? current.is_boolean() : is_number(current));
    field.editable = member(record, "capability") == "editable" && usable;
    field.explicit_selection = member(record, "explicit_selection") == true;
    if (starts_with(field.key, "power_relationship.")) field.raw = digits(member(record, "raw"));
    if (field.kind == EditorField::Kind::number) field.initial = digits(current, field.factor);
    field.record = std::move(record);
    return field;
}
// The draft that changes nothing.
void clear_draft(EditorField& field) {
    const Json& current = member(field.record, "current");
    field.text = field.initial;
    field.on = current == true;
    field.selected = false;
    field.choice = 0;
    for (std::size_t i = 0; i < field.choices.size(); ++i)
        if (same(field.choices[i].value, current)) field.choice = i;
}

double limit(const Json& value) { return is_number(value) ? value.get<double>() : std::nan(""); }

// The same bounds and precision the BIOS plan and the model inputs are checked against when the
// edit is prepared, told here while the user types.
std::string number_problem(const EditorField& field, double value) {
    const Json& record = field.record;
    const bool model = starts_with(field.key, "registry."), real = member(record, "encoding") == "f";
    const double low = std::max(limit(member(record, "minimum")), model ? 1.0 : -HUGE_VAL);
    double high = limit(member(record, "maximum"));
    if (std::isnan(low) || std::isnan(high)) return tr("The allowed range of this field is unknown.");
    if (model) high = std::min<double>(high, UINT32_MAX);
    if (!(low <= value && value <= high))
        return text("Allowed: %s to %s %s.", digits(low / field.factor).c_str(), digits(high / field.factor).c_str(),
                    tr(field.unit.c_str()));
    const auto marked = [&](const char* name) { return member(record, name) == true; };
    const bool whole = model || marked("factory_effective") || marked("factory_rated") || marked("whole_uv");
    const double scale = is_number(member(record, "scale")) ? record["scale"].get<double>() : 1;
    const double steps = whole ? 1 : scale, raw = value * scale;
    if ((whole || !real) && value * steps != std::floor(value * steps))
        return text("This field is stored in steps of %s %s.", digits(1 / steps / field.factor).c_str(),
                    tr(field.unit.c_str()));
    if (real && static_cast<double>(static_cast<float>(raw)) != raw)
        return tr("The stored float32 format cannot hold this value exactly.");
    return {};
}

void evaluate(EditorField& field) {
    const Json& current = member(field.record, "current");
    field.value = nullptr;
    field.problem.clear();
    if (!field.editable || (field.explicit_selection && !field.selected)) return;
    if (field.kind == EditorField::Kind::number) {
        if (!field.explicit_selection && field.text == field.initial) return;
        const auto from = field.text.find_first_not_of(" \t"), to = field.text.find_last_not_of(" \t");
        const char *first = field.text.data(), *last = first;
        if (from != std::string::npos) {
            last = first + to + 1;
            first += from;
        }
        if (last - first > 1 && *first == '+' && first[1] != '-') ++first;
        double typed = 0;
        const auto parsed = std::from_chars(first, last, typed);
        if (parsed.ec != std::errc() || parsed.ptr != last || !std::isfinite(typed)) {
            field.problem = tr("Enter a number. Use a point as the decimal separator.");
            return;
        }
        double value = typed * field.factor;
        // 1.001 W is 1000.9999999999999 mW: a value shown in larger units is a whole number when stored.
        if (field.factor != 1 && std::abs(value - std::round(value)) <= std::abs(value) * 1e-12) value = std::round(value);
        if (!field.explicit_selection && current == value) return;
        field.problem = number_problem(field, value);
        if (!field.problem.empty()) return;
        field.value = value == std::floor(value) ? Json(static_cast<std::int64_t>(value)) : Json(value);
        return;
    }
    const Json value = field.kind == EditorField::Kind::flag ? Json(field.on) : field.choices[field.choice].value;
    if (value.is_null() || (!field.explicit_selection && value == current)) return;
    if (value == true && member(field.record, "disable_only") == true && current != true) {
        field.problem = tr("Enabling an idle-power entry that this BIOS disables is unverified.");
        return;
    }
    field.value = value;
}

// The words that depend on the language.
void describe_field(EditorField& field) {
    const Json &current = member(field.record, "current"), &clamp = member(field.record, "upper_clamp_binding");
    const std::string unit = std::string(" ") + tr(field.unit.c_str());
    field.search = fold(field.label + "\n" + field.key + "\n" + tr(field.label.c_str()));
    field.detail = detail_of(field.key, field.record);
    if (field.kind == EditorField::Kind::flag) field.stored = switched(current);
    else if (field.kind == EditorField::Kind::choice)
        field.stored = current.is_null() ? tr("not set") : current == true ? tr("forced") : tr("suppressed");
    else if (current.is_null()) field.stored = tr("unavailable");
    else if (field.explicit_selection && clamp.is_object())
        field.stored = digits(member(clamp, "lower_uv"), field.factor) + ".." + field.initial + unit;
    else field.stored = field.initial + unit;
    evaluate(field);
}

std::string change_line(const EditorField& field) {
    const std::string label = tr(field.label.c_str()), unit = std::string(" ") + tr(field.unit.c_str());
    const Json &current = member(field.record, "current"), &clamp = member(field.record, "upper_clamp_binding");
    if (field.kind == EditorField::Kind::flag)
        return label + ": " + switched(current) + " -> " + switched(field.value);
    if (field.kind == EditorField::Kind::choice) {
        const auto name = [&](const Json& value) {
            for (const auto& one : field.choices)
                if (same(one.value, value)) return tr(one.label);
            return tr("unavailable");
        };
        return label + ": " + name(current) + " -> " + name(field.value);
    }
    const std::string after = digits(field.value, field.factor);
    if (field.explicit_selection && clamp.is_object())
        return text("%s: bounds %s..%s -> %s..%s %s", label.c_str(),
                    digits(member(clamp, "lower_uv"), field.factor).c_str(), field.initial.c_str(), after.c_str(),
                    after.c_str(), field.unit.c_str());
    return label + ": " + field.initial + " -> " + after + unit;
}

// ---- the notes of a receipt -------------------------------------------------------------------------------------

const Json& at(const Json& value, std::initializer_list<const char*> path) {
    const Json* found = &value;
    for (const char* name : path) found = &member(*found, name);
    return *found;
}
int schema_of(const Json& contract) {
    const Json& schema = member(contract, "schema");
    return integer_in(schema, 0, 1000) ? schema.get<int>() : 0;
}
bool selected(const Json& receipt, const char* contracts) { return !member(receipt, contracts).empty(); }
// "P0/P2" for a configured P-state mask.
std::string pstates(const Json& mask) {
    if (!integer_in(mask, 0, UINT32_MAX)) return tr("unavailable");
    std::vector<std::string> names;
    for (unsigned i = 0; i < 32; ++i)
        if (mask.get<std::uint32_t>() >> i & 1) names.push_back("P" + std::to_string(i));
    return names.empty() ? tr("none") : joined(names, "/");
}
std::string configured(const Json& controller) {
    return member(controller, "supported") == true ? pstates(member(controller, "configured_pstate_mask"))
                                                   : tr("unavailable");
}
const char* support(const Json& before, const Json& after) {
    return member(after, "supported") == true ? tr("retained")
           : member(before, "supported") == true ? tr("removed")
                                                 : tr("unavailable");
}
bool any_available(const Json& roles) {
    return roles.is_object() &&
           std::any_of(roles.begin(), roles.end(), [](const Json& role) { return member(role, "available") == true; });
}
bool all_queries_lost(const Json& contract) {
    const Json &before = at(contract, {"before", "bit1", "roles"}), &after = at(contract, {"after", "bit1", "roles"});
    return any_available(before) && !after.empty() && !any_available(after);
}

using Lines = std::vector<std::string>;

void difr_notes(const Json& contract, Lines& lines) {
    constexpr const char* labels[][2] = {{"9", "DFPR"}, {"10", "MS DIFR SW-ASR"}, {"11", "MS DIFR CG"}};
    const Json &before = member(contract, "before"), &alternatives = member(contract, "after_alternatives");
    const Json outcomes = !alternatives.empty()
                              ? alternatives
                              : Json::array({{{"controllers", member(contract, "after")},
                                              {"features", member(contract, "after_features")}}});
    const auto feature = [](const Json& features, const char* controller) {
        const Json& word = member(features, controller);
        return integer_in(word, 0, UINT32_MAX) ? text("0x%X", word.get<unsigned>()) : std::string(tr("unavailable"));
    };
    if (outcomes.size() > 1)
        lines.push_back(tr("Driver dependencies allow either of these complete configured outcomes:"));
    for (std::size_t i = 0; i < outcomes.size(); ++i) {
        if (outcomes.size() > 1) lines.push_back(text("Possible outcome %zu:", i + 1));
        for (const auto& [key, label] : labels) {
            const Json &old = at(before, {"controllers", key}), &now = at(outcomes[i], {"controllers", key});
            lines.push_back(text("%s: configured P-states %s -> %s; support %s.", label, configured(old).c_str(),
                                 configured(now).c_str(), support(old, now)));
            const Json& features = member(outcomes[i], "features");
            if (!features.is_null())
                lines.push_back("  " + text("%s configured features: %s -> %s.", label,
                                            feature(member(before, "features"), key).c_str(),
                                            feature(features, key).c_str()));
        }
    }
    lines.push_back(tr("DIFR: loaded P-state routing and configured DFPR/MS DIFR support and masks must match after GPU "
                       "restart. Unsupported controllers have unavailable state masks. Restore verifies the original "
                       "configuration. This checks configuration; physical residency and power savings remain "
                       "unmeasured."));
}

// MS, NVDEC and the media engines: one controller whose support or states change.
void engine_note(const char* name, const Json& before, const Json& after, Lines& lines) {
    lines.push_back(text("%s: configured P-states %s -> %s; support %s.", name,
                         pstates(member(before, "configured_pstate_mask")).c_str(), configured(after).c_str(),
                         member(after, "supported") == true ? tr("retained") : tr("removed")) +
                    " " +
                    tr("Related low-power support and eligibility must also match after the GPU restart. Undo verifies "
                       "the original configuration. Physical residency and power savings remain unmeasured."));
}
void ms_notes(const Json& contract, Lines& lines) {
    const int schema = schema_of(contract);
    const Json& before = schema == 4 ? at(contract, {"before", "core"}) : member(contract, "before");
    engine_note(tr("Memory clock gating"), at(before, {"controllers", "4"}), at(contract, {"after", "controllers", "4"}),
                lines);
    if (schema == 2)
        lines.push_back(tr("The shared MS support query remains readable and reports false. Available MS features are "
                           "reduced; related DIFR support remains."));
    if (schema == 4)
        lines.push_back(tr("Available MS features are reduced while the remaining mapped capability stays supported. Its "
                           "mapping, related support and all captured peers must match the preview."));
}
void media_notes(const char* name, const char* controller, const Json& contract, Lines& lines) {
    engine_note(text("%s low power", name).c_str(), at(contract, {"before", "controllers", controller}),
                at(contract, {"after", "controllers", controller}), lines);
    if (all_queries_lost(contract))
        lines.push_back(tr("All support queries for this auxiliary group become unavailable; the selected controller's "
                           "unsupported reply and the other captured readbacks must match the preview."));
}

// The main controller itself goes away: the driver may settle in one of several complete profiles.
void gr_removed_notes(const Json& contract, const std::string& before, Lines& lines) {
    const Json& profiles = member(contract, "after_profiles");
    std::set<int> cleared;
    std::size_t roles_lost = 0, group_lost = 0;
    for (const Json& profile : profiles) {
        for (const Json& index : member(profile, "cleared"))
            if (integer_in(index, 0, 31)) cleared.insert(index.get<int>());
        roles_lost += !any_available(at(profile, {"bit1", "roles"}));
        group_lost += at(profile, {"main", "bit4_group", "1:0", "available"}) != true;
    }
    std::string lost = cleared.count(2) ? "controller 2 (GR RG)" : "";
    const std::string clock_gating = "controller 4 (MS CG)";
    if (cleared.count(4)) lost = lost.empty() ? clock_gating : text("%s and %s", lost.c_str(), clock_gating.c_str());
    Lines sentences{text("GR power gating: main controller 0 support enabled -> unsupported; configured P-state "
                         "eligibility %s -> unavailable.",
                         before.c_str())};
    if (!lost.empty())
        sentences.push_back(text("Depending on the accepted readback, %s may also become unsupported.", lost.c_str()));
    sentences.push_back(tr("The readback must match an accepted support and configuration profile. Restore verifies the "
                           "original configuration."));
    lines.push_back(joined(sentences, " "));
    if (schema_of(contract) != 10) return;
    if (roles_lost)
        lines.push_back(roles_lost == profiles.size()
                            ? tr("All support queries for one auxiliary group become unavailable.")
                            : tr("Depending on the accepted profile, all support queries for one auxiliary group may "
                                 "become unavailable."));
    if (group_lost)
        lines.push_back(group_lost == profiles.size()
                            ? tr("The final shared capability group becomes unavailable.")
                            : tr("Depending on the accepted profile, the final shared capability group may become "
                                 "unavailable."));
    lines.push_back(tr("The related auxiliary support, configured masks, features and all captured peers must match one "
                       "complete previewed profile. Physical residency and power savings remain unmeasured."));
}
void gr_notes(const Json& contract, Lines& lines) {
    const int schema = schema_of(contract);
    const std::string before = pstates(at(contract, {"before", "controllers", "0", "configured_pstate_mask"}));
    if (schema == 5 || schema == 10) return gr_removed_notes(contract, before, lines);
    const Json& after = member(contract, "after");
    const Json& controllers = schema >= 6 ? member(after, "controllers") : after;
    const bool queries_lost = schema >= 7 && !any_available(at(after, {"bit1", "roles"}));
    const bool group_lost =
        (schema == 6 || schema == 7) && at(after, {"main", "bit4_group", "1:0", "available"}) != true;

    Lines shared;
    if (schema == 8 || schema == 9) {
        shared.push_back(queries_lost
                             ? tr("The selected auxiliary support queries all become unavailable; the main controller "
                                  "remains supported and provides a separate configured-mask and feature readback.")
                             : tr("The selected auxiliary role's support query becomes unavailable while another "
                                  "supported role remains readable."));
        shared.push_back(tr("Related support, configured masks, features and all captured peers must match the preview."));
    } else if (group_lost) {
        shared.push_back(tr("The last contributor to a shared capability group will be removed. All readbacks for that "
                            "group become unavailable; the main controller remains supported and provides a separate "
                            "configuration readback. Other selected shared-capability changes and all untouched peers "
                            "must also match the preview."));
    } else if (schema == 7) {
        shared.push_back(tr("The last contributors to multiple shared auxiliary capabilities will be removed. Their "
                            "support, configured masks and controller features must match the preview; the main "
                            "controller remains supported."));
    } else if (schema == 6) {
        shared.push_back(tr("The last contributor to a shared auxiliary capability will be removed; its support, "
                            "configured P-state mask and controller feature must clear while the main controller remains "
                            "supported and another auxiliary role remains available."));
    } else if (schema == 4) {
        shared.push_back(tr("The last contributors to two shared auxiliary roles will be removed. One role's support, "
                            "configured P-state mask and controller feature must match the preview. The other role's "
                            "support query must become unavailable while another supported role remains readable. Both "
                            "checks must pass; the other auxiliary roles remain unchanged."));
    } else if (schema == 3) {
        shared.push_back(tr("The last contributor to one shared auxiliary role will be removed. Its support query must "
                            "become unavailable while another supported role remains readable. A separate per-P-state "
                            "mask for this role is unavailable."));
    } else if (schema == 2) {
        shared.push_back(tr("The last contributor to one shared auxiliary role will be removed. Its support, configured "
                            "P-state mask and controller feature must match the preview; the other auxiliary roles "
                            "remain unchanged."));
    } else {
        shared.push_back(tr("Shared capability flags are retained."));
    }
    if (schema == 7 && queries_lost)
        shared.push_back(tr("All support queries for the selected auxiliary group also become unavailable; the other "
                            "captured groups and peers must match the preview."));
    lines.push_back(text("GR power gating: configured P-state eligibility %s -> %s. Loaded routing, controller support "
                         "and the other low-power controller masks must stay unchanged.",
                         before.c_str(), pstates(at(controllers, {"0", "configured_pstate_mask"})).c_str()) +
                    " " + joined(shared, " ") + " " +
                    tr("Restore verifies the original configuration. Physical residency and power savings remain "
                       "unmeasured."));
}

void rel_notes(const Json& receipt, Lines& lines) {
    bool fixed = false;
    for (const auto& change : member(receipt, "changes").items()) {
        const std::string suffix = ".REL.value", &key = change.key();
        fixed |= key.size() > suffix.size() && key.compare(key.size() - suffix.size(), suffix.size(), suffix) == 0;
    }
    lines.push_back(
        std::string(fixed ? tr("Selected REL equation bounds must load exactly after restart. A fixed-bounds selection "
                               "sets both bounds equal; an upper-clamp selection changes only the upper bound. Polynomial "
                               "terms and linked equations are retained. Reported REL can differ because of linked "
                               "adjustments, offsets and voltage steps.")
                          : tr("The loaded REL upper clamp must match exactly after restart. Reported REL can remain "
                               "below the clamp and can be rounded to a voltage step.")) +
        " " +
        tr("Linked ALT limits and shared voltage boost may change. Druta checks the retained requests and other loaded "
           "definitions; firmware computes the reported limits. This verifies configuration; physical voltage and "
           "enforcement under load require separate measurement."));
}

void fan_notes(const Json& receipt, Lines& lines) {
    lines.push_back(tr("Fan-policy values must read back exactly after restart. Other curve points, stop settings, cooler "
                       "routing and bounds are preserved. This checks configuration, not measured fan behavior."));
    std::set<std::string> seen;
    for (const Json& contract : member(receipt, "fan_policy_contracts")) {
        const Json &mode = member(contract, "output_mode"), &index = member(contract, "index");
        if (mode.empty() || !seen.insert(index.dump() + string_of(member(contract, "role"))).second) continue;
        if (member(mode, "selected_active") == true) continue;
        const auto name = [](const Json& role) { return role == "level" ? tr("duty") : "RPM"; };
        lines.push_back(text("Policy %s: stored %s coordinate; currently controls %s.", digits(index).c_str(),
                             name(member(contract, "role")), name(member(mode, "coordinate"))));
    }
}

// Contracts whose note needs no value from them, in the order the notes are shown.
constexpr struct {
    const char *contracts, *note;
} kNotes[] = {
    {"voltage_startup_contracts",
     "The selected REL adjustment must take effect during GPU startup before boost replay. Other captured rail words and "
     "voltage definitions must stay exact. Undo verifies the original requests; an un-restorable runtime offset leaves "
     "recovery required."},
    {"linked_current_contracts",
     "The cached base current and its firmware readback must match after GPU restart. Other loaded power definitions and "
     "requests must stay exact. Relationship weights and lower firmware votes can make the target's effective limit "
     "differ from this base current. Undo verifies the original settings. This checks configuration and reported limits; "
     "physical enforcement is unmeasured."},
    {"voltage_contracts",
     "VMIN must read back exactly after restart; voltage-step rounding triggers undo. Existing rail offsets and other "
     "reported limits are preserved."},
    {"voltage_ceiling_contracts",
     "Loaded voltage equations and reported limits must match after restart; voltage-step rounding triggers undo. ALT is "
     "an addend to REL and can change shared voltage boost on both rails. The boost request and rail offsets are "
     "retained. Effective limits are computed by firmware; this verifies configuration, not measured regulator voltage "
     "or enforcement under load."},
    {"voltage_rel_contracts", nullptr},
    {"model_peer_contracts",
     "Evaluated model inputs and cached overrides must match after restart. Hardware values, peer inputs and other model "
     "configuration are preserved. IDDQ physical units remain unresolved; changing an IDDQ input may also change "
     "calculated voltage limits on linked rails."},
    {"fan_policy_contracts", nullptr},
    {"fan_stop_contracts",
     "Zero-RPM support and enable flags change across every affected fan policy. All flags must match after restart; "
     "curves, routing and cooler settings are preserved."},
    {"clock_bios_contracts",
     "Clock bounds must match the driver's loaded domain table after restart. Other clock metadata and current user "
     "requests are preserved."},
    {"factory_clock_contracts",
     "Factory offsets must match after restart, including any linked XBAR offset. Your per-domain offsets and VF tuning "
     "requests are preserved. Reported frequencies may change as the driver evaluates the new factory values."},
    {"rated_clock_contracts",
     "The rated clock must match after restart, including any record linked by its original frequency. Your per-domain "
     "offsets and VF tuning requests are preserved. Rated clocks are metadata; actual operating clocks depend on the "
     "GPU's running policies."},
};

// ---- the DIFR read-out --------------------------------------------------------------------------------------------

std::string difr_report(const Json& observation) {
    Lines lines{"Loaded P-state to LPWR mapping:"};
    for (const Json& row : at(observation, {"pstates", "rows"})) {
        const Json& index = member(row, "lpwr_index");
        lines.push_back("  " + pstates(member(row, "pstate_id_mask")) + ": LPWR selector " +
                        (index == 0xFF ? "FF (unassigned)" : digits(index)));
    }
    lines.push_back("Configured support and P-state masks:");
    for (const auto& [key, label] : {std::pair{"9", "DFPR"}, {"10", "MS DIFR SW-ASR"}, {"11", "MS DIFR CG"}}) {
        const Json &row = at(observation, {"controllers", key}), &mask = member(row, "configured_pstate_mask");
        lines.push_back(std::string("  ") + label + ": " +
                        (member(row, "available") != true ? "support readback unavailable"
                         : member(row, "supported") == false ? "support no; state mask unavailable"
                         : member(row, "states_available") != true || !integer_in(mask, 0, UINT32_MAX)
                             ? "support yes; state mask unavailable"
                             : "support yes; configured states " + pstates(mask) +
                                   text(" (0x%X)", mask.get<unsigned>())));
    }
    return joined(lines, "\n");
}

std::string slot_of(dc_gpu* gpu) {
    dc_gpu_identity identity{};
    identity.size = sizeof(identity);
    return gpu && dc_gpu_identity_get(gpu, &identity) == DC_OK ? identity.slot : "";
}

}  // namespace

// ---- reading --------------------------------------------------------------------------------------------------------

namespace {
template <typename Read>
void part(EditorData& data, Part name, const Read& read) {
    try {
        read();
    } catch (const std::exception& error) {
        data.error(name) = *error.what() ? error.what() : "Unknown error";
    }
}
Target find_recovery(dc_gpu* gpu, Host& host, EditorData& data) {
    Target target;
    data.slot = slot_of(gpu);
    part(data, Part::target, [&] {
        require(gpu, "No GPU is selected", Fault::identity);
        target = host.resolve(gpu);
        data.slot = target.slot;
    });
    if (!data.slot.empty()) part(data, Part::receipt, [&] {
        data.receipt = data.error(Part::target).empty() ? active_receipt(host, target) : recovery_receipt(host, data.slot);
    });
    return target;
}
}  // namespace

EditorData read_recovery(dc_gpu* gpu, Host& host) {
    EditorData data;
    find_recovery(gpu, host, data);
    return data;
}

EditorData read_editor(dc_gpu* gpu, Host& host) {
    EditorData data;
    const Target target = find_recovery(gpu, host, data);
    data.fields_read = true;
    if (!data.error(Part::target).empty()) return data;
    part(data, Part::bios, [&] {
        Json inspection = inspect_bios(read_image(gpu));
        part(data, Part::weights, [&] { data.error(Part::weights) = annotate_power_weights(gpu, inspection); });
        data.inspection = std::move(inspection);
    });
    part(data, Part::model_inputs, [&] { data.model_inputs = read_model_inputs(gpu); });
    part(data, Part::driver_flags, [&] { data.driver_flags = perf_limit_flags.read(gpu); });
    part(data, Part::all_pstates, [&] { data.all_pstates = all_pstate_flags.read(gpu); });
    part(data, Part::clock_vf, [&] { data.clock_vf = clock_vf_flags.read(gpu); });
    part(data, Part::startup, [&] {
        const Json observation = read_startup(gpu);
        data.startup = {{"observation", observation}, {"registry", entry_of(host.registry(target), kStartupValue)}};
    });
    part(data, Part::difr, [&] { data.difr = difr_family.read(gpu); });
    return data;
}

// ---- the editor -------------------------------------------------------------------------------------------------------

void Editor::say(std::string message, bool ok) {
    status_ = std::move(message);
    status_ok_ = ok;
}
void Editor::begin(State state) {
    state_ = state;
    say(state == State::reading     ? tr("Reading the BIOS fields and driver settings...")
        : state == State::preparing ? tr("Preparing the preview...")
                                    : tr("Starting the override helper. Druta closes when it has started."));
}

void Editor::set_data(EditorData data) {
    if (data.slot.empty()) data.slot = data_.slot;
    if (data.slot != data_.slot) {
        const std::string filter = std::move(filter_);
        *this = Editor();
        filter_ = filter;
        data_.slot = data.slot;
    }
    data_.receipt = std::move(data.receipt);
    data_.error(Part::receipt) = data.error(Part::receipt);
    const std::string transaction = string_of(member(data_.receipt, "state"));
    if (!data.fields_read) {
        if (busy()) return;
        if (!data.error(Part::receipt).empty())
            say(text("Could not discover saved undo: %s", data.error(Part::receipt).c_str()), false);
        else if (!data_.receipt.is_null()) say(text("Saved override transaction: %s", transaction.c_str()));
        return;
    }
    preview_ = nullptr;
    summary_.clear();
    state_ = State::idle;
    if (!data.error(Part::target).empty()) {
        state_ = State::error;
        return say(text("Could not refresh adapter fields: %s", data.error(Part::target).c_str()), false);
    }

    // A part that could not be read again keeps what was established before.
    const bool startup_known = !data_.startup.is_null();
    data_.fields_read = true;
    data_.errors = data.errors;
    const std::pair<Part, Json EditorData::*> parts[] = {
        {Part::bios, &EditorData::inspection},       {Part::model_inputs, &EditorData::model_inputs},
        {Part::driver_flags, &EditorData::driver_flags}, {Part::all_pstates, &EditorData::all_pstates},
        {Part::clock_vf, &EditorData::clock_vf},     {Part::startup, &EditorData::startup},
        {Part::difr, &EditorData::difr}};
    for (const auto& [name, value] : parts)
        if (data.error(name).empty()) data_.*value = std::move(data.*value);
    build();

    Lines errors;
    notes_.clear();
    for (std::size_t i = 0; i < static_cast<std::size_t>(Part::count); ++i) {
        const Part name = static_cast<Part>(i);
        if (data_.errors[i].empty() || name == Part::difr) continue;
        const std::string line = std::string(part_name(name)) + ": " + data_.errors[i];
        // Most GPUs have no startup adjustment; that is no failed read.
        (name == Part::startup && !startup_known ? notes_ : errors).push_back(line);
    }
    for (const Json& one : member(data_.inspection, "diagnostics"))
        notes_.push_back(string_of(member(one, "group")) + ": " + string_of(member(one, "message")));

    std::size_t fields = 0;
    for (const EditorSection& section : sections_) fields += section.fields.size();
    std::string message = text("Read %zu fields from %s.", fields, data_.slot.c_str());
    if (!data_.receipt.is_null()) message += " " + text("Last transaction: %s.", transaction.c_str());
    if (!errors.empty())
        message += " " + text("Previous values retained where refresh failed: %s", joined(errors, "; ").c_str());
    say(std::move(message), errors.empty());
}

void Editor::build() {
    sections_.clear();
    const auto add = [&](const std::string& group, Json record) {
        auto section = std::find_if(sections_.begin(), sections_.end(), [&](const auto& s) { return s.name == group; });
        if (section == sections_.end()) section = sections_.insert(section, {group, {}, {}, 0});
        EditorField field = make_field(std::move(record));
        clear_draft(field);
        describe_field(field);
        const auto same_key = std::find_if(section->fields.begin(), section->fields.end(),
                                           [&](const EditorField& other) { return other.key == field.key; });
        if (same_key == section->fields.end()) section->fields.push_back(std::move(field));
        else *same_key = std::move(field);
    };
    for (const Json& record : member(data_.inspection, "fields")) add(string_of(member(record, "group")), record);
    for (const Json& input : member(data_.model_inputs, "inputs"))
        add(kModelGroup, model_record(input, data_.model_inputs));
    for (const FlagField& flag : kFlagFields) {
        const Json& observation = flag.part == Part::driver_flags  ? data_.driver_flags
                                  : flag.part == Part::all_pstates ? data_.all_pstates
                                                                   : data_.clock_vf;
        // A driver without one of the performance-limit flags simply does not list it.
        if (observation.is_null() || (flag.part == Part::driver_flags && !observation.contains(flag.member))) continue;
        add(kDriverGroup, flag_record(flag, observation));
    }
    if (!data_.startup.is_null()) add(kDriverGroup, startup_record(data_.startup));
    difr_text_ = data_.difr.is_null() ? "" : difr_report(data_.difr);
    count();
    set_filter(filter_);
}

void Editor::set_prepared(Json receipt) {
    if (state_ != State::preparing) return;
    preview_ = nullptr;
    summary_.clear();
    const auto refuse = [&](const char* why) {
        state_ = State::error;
        say(why, false);
    };
    Json wanted;
    try {
        wanted = edit();
    } catch (const Error&) {
        return refuse(tr("Values changed while the preview was prepared. Preview them again."));
    }
    for (const char* group : kChangeGroups) {
        const Json &asked = member(wanted, group), &got = member(receipt, group);
        if (asked.empty() ? !got.empty() : asked != got)
            return refuse(tr("Values changed while the preview was prepared. Preview them again."));
    }
    if (at(receipt, {"target", "slot"}) != data_.slot)
        return refuse(tr("The selected GPU changed. Read the fields again."));
    if (!member(wanted, "changes").empty() &&
        member(receipt, "before_image_sha256") != member(data_.inspection, "sha256"))
        return refuse(tr("The running BIOS changed; read fields again before previewing."));
    preview_ = std::move(receipt);
    summary_ = describe(preview_);
    state_ = State::prepared;
    say(tr("Preview ready. Registry settings have not changed."));
}

void Editor::set_error(const std::string& message) {
    const char* context = state_ == State::reading     ? "Could not refresh adapter fields: %s"
                          : state_ == State::launching ? "Could not start override helper: %s"
                                                       : "Could not prepare overrides: %s";
    // A helper that did not start changed nothing: the preview can be applied again.
    if (state_ != State::launching) {
        preview_ = nullptr;
        summary_.clear();
    }
    state_ = State::error;
    say(text(context, message.c_str()), false);
}

// ---- drafts ------------------------------------------------------------------------------------------------------------

void Editor::changed(EditorField& field) {
    evaluate(field);
    count();
    preview_ = nullptr;
    summary_.clear();
    if (busy()) return;
    state_ = State::idle;
    say(edited_ ? tr("Values staged in this window. Preview changes before applying.") : tr("No fields changed."));
}
void Editor::sync_language() {
    if (language_ == ui_language()) return;
    language_ = ui_language();
    for (EditorSection& section : sections_)
        for (EditorField& field : section.fields) describe_field(field);
    set_filter(filter_);
    if (!preview_.is_null()) summary_ = describe(preview_);
}
void Editor::count() {
    edited_ = problems_ = 0;
    for (EditorSection& section : sections_) {
        section.edited = 0;
        for (const EditorField& field : section.fields) {
            section.edited += !field.value.is_null() || !field.problem.empty();
            problems_ += !field.problem.empty();
        }
        edited_ += section.edited;
    }
}
void Editor::set_text(EditorField& field, const std::string& typed) {
    field.text = typed;
    changed(field);
}
void Editor::set_flag(EditorField& field, bool on) {
    field.on = on;
    changed(field);
}
void Editor::set_choice(EditorField& field, std::size_t choice) {
    if (choice >= field.choices.size()) return;
    field.choice = choice;
    changed(field);
}
void Editor::set_selected(EditorField& field, bool on) {
    field.selected = on;
    changed(field);
}
void Editor::reset(EditorField& field) {
    clear_draft(field);
    changed(field);
}
EditorField* Editor::find(const std::string& key) {
    for (EditorSection& section : sections_)
        for (EditorField& field : section.fields)
            if (field.key == key) return &field;
    return nullptr;
}
void Editor::set_filter(const std::string& filter) {
    filter_ = filter;
    const std::string wanted = fold(filter);
    for (EditorSection& section : sections_) {
        section.shown.clear();
        const bool whole = fold(section.name + "\n" + tr(section.name.c_str())).find(wanted) != std::string::npos;
        for (std::size_t i = 0; i < section.fields.size(); ++i)
            if (whole || section.fields[i].search.find(wanted) != std::string::npos) section.shown.push_back(i);
    }
}

Json Editor::edit() const {
    require(!problems_, "A changed value is not valid");
    Json edit = Json::object();
    for (const EditorSection& section : sections_)
        for (const EditorField& field : section.fields) {
            if (field.value.is_null()) continue;
            const auto route = std::find_if(std::begin(kRoutes), std::end(kRoutes),
                                            [&](const Route& one) { return starts_with(field.key, one.prefix); });
            if (route == std::end(kRoutes)) edit["changes"][field.key] = field.value;
            else edit[route->group][field.key.substr(std::string(route->prefix).size())] = field.value;
        }
    return edit;
}

std::vector<std::string> Editor::describe(const Json& receipt) const {
    Lines lines;
    for (const EditorSection& section : sections_)
        for (const EditorField& field : section.fields)
            if (!field.value.is_null()) lines.push_back(change_line(field));
    const Lines notes = receipt_notes(receipt);
    lines.insert(lines.end(), notes.begin(), notes.end());
    lines.push_back(tr("GPU restart required. Undo saved before applying."));
    lines.push_back(text("Receipt: %s", string_of(member(receipt, "path")).c_str()));
    return lines;
}

std::vector<std::string> receipt_notes(const Json& receipt) {
    Lines lines;
    for (const Json& value : member(receipt, "clock_vf_changes"))
        if (value == false) {
            lines.push_back(tr("Disabling either VF check also changes a derived VF processing mode."));
            break;
        }
    if (selected(receipt, "power_weight_contracts"))
        lines.push_back(tr("Relationship weights: the selected multiplier and retained INFO data are checked after driver "
                           "refresh; Restore verifies the previous configuration. This does not measure enforcement."));
    if (selected(receipt, "lpwr_contracts")) difr_notes(receipt["lpwr_contracts"], lines);
    if (selected(receipt, "ms_contracts")) ms_notes(receipt["ms_contracts"], lines);
    if (selected(receipt, "nvdec_contracts")) media_notes("NVDEC", "12", receipt["nvdec_contracts"], lines);
    if (selected(receipt, "media_contracts")) {
        const Json& contract = receipt["media_contracts"];
        for (const auto& [family, name, controller] :
             {std::tuple{"nvenc", "NVENC", "13"}, {"ofa", "OFA", "14"}, {"nvjpg", "NVJPG", "15"}})
            if (member(contract, "family") == family) media_notes(name, controller, contract, lines);
    }
    if (selected(receipt, "grpg_contracts")) gr_notes(receipt["grpg_contracts"], lines);
    for (const auto& [contracts, note] : kNotes) {
        if (!selected(receipt, contracts)) continue;
        if (note) lines.push_back(tr(note));
        else if (contracts == std::string("fan_policy_contracts")) fan_notes(receipt, lines);
        else rel_notes(receipt, lines);
    }
    std::set<std::string> coupled;  // policies whose maximum the driver derives from the default limit
    for (const Json& contract : member(receipt, "policy_contracts")) {
        const std::string policy = digits(member(contract, "policy"));
        if (member(contract, "mode") != "rated-maximum" || !coupled.insert(policy).second) continue;
        std::string unit = string_of(member(contract, "unit"));
        const double factor = factor_of(unit);
        lines.push_back(text("Policy %s active maximum: %s -> %s %s (follows the default limit).", policy.c_str(),
                             digits(at(contract, {"before_bounds", "maximum"}), factor).c_str(),
                             digits(at(contract, {"after_bounds", "maximum"}), factor).c_str(), unit.c_str()));
    }
    return lines;
}

}  // namespace druta::ui::overrides
