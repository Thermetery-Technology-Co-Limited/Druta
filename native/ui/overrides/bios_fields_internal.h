// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Shared by the bios_fields*.cpp files only.
#pragma once

#include "bios_fields.h"

namespace druta::ui::overrides {

inline constexpr Fault kLayout = Fault::malformed;
[[noreturn]] inline void bad_layout(const std::string& message) { fail(message, kLayout); }

// value as an integer when it is one that a JSON integer can hold.
Json number(double value);

// An editable or read-only value at one or more offsets of the image.
struct Field {
    std::string key, label;
    const char* group;
    std::size_t at;
    char encoding;  // B u8, H u16, h i16, I u32, i i32, f float32
    const char* units;
    Json minimum, maximum;  // displayed units; null means what the encoding can hold
    int scale = 1;          // encoded = displayed * scale
    std::uint32_t mask = 0;  // non-zero for a flag
    bool editable = true;
    std::string reason;
    Json details = Json::object();     // additional members of the record
    std::vector<std::size_t> offsets;  // when the value is stored more than once
    bool copies_agree = true;          // the stored copies must be equal

    Field(std::string k, std::string l, const char* g, std::size_t offset, char e, const char* u)
        : key(std::move(k)), label(std::move(l)), group(g), at(offset), encoding(e), units(u) {}
    Field& range(Json low, Json high) {
        minimum = std::move(low);
        maximum = std::move(high);
        return *this;
    }
    Field& scaled(int by) {
        scale = by;
        return *this;
    }
    Field& flag(std::uint32_t bits) {
        mask = bits;
        return *this;
    }
    Field& allow(bool when, std::string why_not = "") {
        editable = when;
        reason = when ? "" : std::move(why_not);
        return *this;
    }
    Field& allow(bool when, std::string when_allowed, std::string why_not) {
        editable = when;
        reason = std::move(when ? when_allowed : why_not);
        return *this;
    }
    Field& with(Json members) {
        details = std::move(members);
        return *this;
    }
    Field& stored_at(std::vector<std::size_t> copies, bool agree = true) {
        offsets = std::move(copies);
        copies_agree = agree;
        return *this;
    }
};

class BiosDecoder {
public:
    explicit BiosDecoder(const BiosImage& image) : image_(image) {}
    Json report();
    void voltage();

private:
    // A failure leaves the other groups intact; what this group already
    // decoded stays visible, read-only.
    template <typename Decode>
    void group(const std::string& name, const Decode& decode) {
        const std::size_t before = fields_.size();
        try {
            decode();
        } catch (const Error& error) {
            for (std::size_t i = before; i < fields_.size(); ++i) {
                fields_[i]["capability"] = "read-only";
                fields_[i]["reason"] = error.what();
            }
            diagnose(name, error.what());
        }
    }
    void diagnose(const std::string& name, const std::string& message) {
        diagnostics_.push_back({{"group", name}, {"message", message}});
    }
    BiosTable table(const std::string& name, std::size_t offset, const std::vector<TableShape>& shapes,
                    std::optional<std::uint32_t> owner = std::nullopt);
    Json& add(const Field& field);
    double read(char encoding, std::size_t at) const;

    void power();
    void linked_current(const BiosTable& table, std::uint32_t policy, bool milliwatts);
    void power_relationships(const BiosTable& table, const std::vector<bool>& short_targets);
    void clocks();
    void factory();
    void thermal();
    void perf();
    void lpwr();
    void fans();
    void gp10x_voltage(std::size_t rail);

    const BiosImage& image_;
    Json fields_ = Json::array(), tables_ = Json::array(), diagnostics_ = Json::array(), constraints_ = Json::array();
    Json fan_binding_;
};

// The relationships between fields, on the values an edit would produce.
// changed holds the edited keys; relationships no edited key takes part in are
// not judged. all_fans judges every fan relationship regardless.
using Values = std::map<std::string, double>;  // a flag counts as 0 or 1
using FieldIndex = std::map<std::string, const Json*>;
FieldIndex index_fields(const Json& fields);
void check_constraints(const Json& constraints, const Values& values, const FieldIndex& fields, const Json& changed,
                       bool all_fans = false);

inline bool starts_with(const std::string& text, const std::string& prefix) {
    return text.compare(0, prefix.size(), prefix) == 0;
}
inline bool ends_with(const std::string& text, const std::string& suffix) {
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

}  // namespace druta::ui::overrides
