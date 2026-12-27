// Copyright (C) 2026 Thermetery Technology Co Limited
// Table layouts adapted from the NVIDIA VBIOS Vix Editor, Copyright (C) 2026 panchovix.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "bios_fields_internal.h"

#include <algorithm>
#include <cmath>
#include <set>

namespace druta::ui::overrides {
namespace {

using Indices = std::vector<std::uint32_t>;

constexpr std::uint32_t kNone = 0xFFFF;  // an absent equation
constexpr std::uint32_t kEquationObject = 0x14;
constexpr std::size_t kEquationSize = 25, kTermSize = 5, kVariables = 255, kRailSize = 65;
constexpr std::size_t kVfeHeader = 14, kRailHeader = 5;
constexpr double kLargestUv = 2147483647;

// Equation classes. The operands of kMinMax and kCompare are other equations.
constexpr int kConstantOrQuadratic = 1, kMinMax = 2, kCompare = 3, kPolynomial = 7;

// One 25-byte equation: class, variable, link to the next equation of the sum,
// clamp, three coefficients or the operands, output type.
struct Equation {
    std::size_t at;
    int type, variable, output;
    std::uint32_t next;
    double low, high, c0, c1, c2;
    Indices operands;  // of kMinMax and kCompare

    Equation(const BiosImage& image, std::size_t base, std::uint32_t index) : at(base + kEquationSize * index) {
        const Bytes row = image.span(at, kEquationSize);
        type = row[0];
        variable = row[1];
        output = row[23] & 15;
        next = split_word(row, 2, 24);
        low = f32(row, 3), high = f32(row, 7);
        c0 = f32(row, 11), c1 = f32(row, 15), c2 = f32(row, 19);
        if (type == kMinMax) operands = {split_word(row, 11, 15), split_word(row, 12, 16)};
        if (type == kCompare) operands = {split_word(row, 15, 19), split_word(row, 16, 20)};
    }
    bool bounded() const { return std::isfinite(low) && std::isfinite(high); }
    // Always evaluates to c0 microvolts.
    bool constant() const { return low == high && low == c0 && c1 == 0 && c2 == 0; }

private:
    static std::uint32_t split_word(const Bytes& row, std::size_t low_byte, std::size_t high_byte) {
        return row[low_byte] | std::uint32_t{row[high_byte]} << 8;
    }
};

// Conservative bounds of an equation and everything added to it, or nothing
// when any part is not understood, cyclic or chained more than 513 deep.
class VoltageRange {
public:
    VoltageRange(const BiosImage& image, std::size_t base, std::uint32_t count)
        : image_(image), base_(base), nodes_(count) {}

    std::optional<std::pair<double, double>> of(std::uint32_t first) {
        if (first != kNone && !visit(first, 0)) {
            nodes_.assign(nodes_.size(), {});  // what a failed walk left behind says nothing about another start
            return std::nullopt;
        }
        return sum(first);
    }

private:
    static constexpr int kDeepest = 513;
    struct Node {
        enum { fresh, active, done } state = fresh;
        int depth = 0;  // of the longest chain starting here
        std::uint32_t next = kNone;
        double low = 0, high = 0;
    };

    std::pair<double, double> sum(std::uint32_t index) const {
        double low = 0, high = 0;
        for (; index != kNone; index = nodes_[index].next) low += nodes_[index].low, high += nodes_[index].high;
        return {low, high};
    }
    bool visit(std::uint32_t index, int ancestors) {
        if (index >= nodes_.size()) return false;
        Node& node = nodes_[index];
        if (node.state == Node::done) return ancestors + node.depth <= kDeepest;
        if (node.state == Node::active || ancestors >= kDeepest) return false;
        node.state = Node::active;
        const Equation equation(image_, base_, index);
        if (equation.output != 2 || !equation.bounded() || equation.low > equation.high) return false;
        double low = -HUGE_VAL, high = HUGE_VAL;
        if (equation.type == kConstantOrQuadratic) {
            if (equation.c1 == 0 && equation.c2 == 0 && std::isfinite(equation.c0)) low = high = equation.c0;
        } else if (!equation.operands.empty()) {
            low = HUGE_VAL, high = -HUGE_VAL;
            for (const std::uint32_t operand : equation.operands) {
                if (operand != kNone && !visit(operand, ancestors + 1)) return false;
                if (operand != kNone) node.depth = std::max(node.depth, nodes_[operand].depth);
                const auto [operand_low, operand_high] = sum(operand);
                low = std::min(low, operand_low);
                high = std::max(high, operand_high);
            }
        } else if (equation.type != kPolynomial) {
            return false;
        }
        node.low = std::max(equation.low, std::min(equation.high, low));
        node.high = std::min(equation.high, std::max(equation.low, high));
        if (std::abs(node.low) >= 1e30 || std::abs(node.high) >= 1e30) return false;
        if (equation.next != kNone) {
            if (!visit(equation.next, ancestors + 1)) return false;
            node.depth = std::max(node.depth, nodes_[equation.next].depth);
        }
        node.next = equation.next;
        ++node.depth;
        node.state = Node::done;
        return true;
    }

    const BiosImage& image_;
    std::size_t base_;
    std::vector<Node> nodes_;
};

// The variable and coefficient terms of a class 7 equation: a run of five-byte
// records (class, value) in the table after the equations.
struct Terms {
    std::size_t first, variables, coefficients;
    std::size_t end() const { return first + variables + coefficients; }
};
Terms terms_of(const BiosImage& image, std::size_t at) {
    static constexpr std::size_t coefficients[] = {0, 3, 6, 10};
    const std::size_t variables = image.byte(at + 13) & 15;
    if (variables < 1 || variables > 3) bad_layout("VFE polynomial terms exceed understood geometry");
    return {image.word(at + 11), variables, coefficients[variables]};
}
enum TermClass { kLiteral = 1, kVariable = 2, kEquation = 3 };

// Everything reachable from index, itself included, in order.
Json reachable(std::uint32_t index, const EquationUsers& links) {
    std::set<std::uint32_t> seen;
    Indices todo{index};
    while (!todo.empty()) {
        const std::uint32_t next = todo.back();
        todo.pop_back();
        if (!seen.insert(next).second) continue;
        if (const auto found = links.find(next); found != links.end())
            todo.insert(todo.end(), found->second.begin(), found->second.end());
    }
    return seen;
}

}  // namespace

EquationUsers voltage_equation_users(const BiosImage& image, std::size_t vfe, std::size_t base, std::uint32_t count) {
    image.span(base, kEquationSize * count);
    const auto type = [&](std::uint32_t index) { return image.byte(base + kEquationSize * index); };
    const std::size_t terms = base + kEquationSize * count;
    std::size_t term_count = 0;
    for (std::uint32_t i = 0; i < count && !term_count; ++i) {
        if (type(i) != kPolynomial) continue;
        if (image.byte(vfe + 11) != kTermSize) bad_layout("unrecognized VFE polynomial term stride");
        term_count = image.word(vfe + 12);
        if (!term_count) bad_layout("VFE polynomial term table is absent");
        image.own(vfe, terms + kTermSize * term_count - vfe, kEquationObject);
    }
    EquationUsers users;
    std::vector<Indices> links(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const int kind = type(i);
        if (kind > 4 && kind != kPolynomial) bad_layout("unrecognized VFE equation kind in sharing graph");
        if (!kind) continue;
        const Equation equation(image, base, i);
        Indices targets{equation.next};
        targets.insert(targets.end(), equation.operands.begin(), equation.operands.end());
        if (kind == kPolynomial) {
            const Terms run = terms_of(image, equation.at);
            if (run.end() > term_count) bad_layout("VFE polynomial terms exceed understood geometry");
            for (std::size_t j = run.first; j < run.end(); ++j) {
                const std::size_t at = terms + kTermSize * j;
                switch (image.byte(at)) {
                    case kLiteral:
                        if (!std::isfinite(image.real(at + 1))) bad_layout("nonfinite VFE polynomial literal");
                        break;
                    case kVariable:
                        if (image.byte(at + 1) >= image.byte(vfe + 3))
                            bad_layout("VFE polynomial variable exceeds its table");
                        break;
                    case kEquation:
                        targets.push_back(image.word(at + 1));
                        if (targets.back() == kNone) bad_layout("VFE polynomial equation term is absent");
                        break;
                    default: bad_layout("unrecognized active VFE polynomial term kind");
                }
            }
        }
        for (const std::uint32_t target : targets) {
            if (target == kNone) continue;
            if (target >= count || !type(target)) bad_layout("VFE equation link does not identify an active equation");
            links[i].push_back(target);
            Indices& known = users[target];
            if (known.empty() || known.back() != i) known.push_back(i);
        }
    }
    // Remove equations nobody uses until none is left; a cycle never empties.
    Indices uses(count), ready;
    for (const Indices& targets : links)
        for (const std::uint32_t target : targets) ++uses[target];
    for (std::uint32_t i = 0; i < count; ++i)
        if (!uses[i]) ready.push_back(i);
    std::size_t removed = 0;
    for (; !ready.empty(); ++removed) {
        const std::uint32_t i = ready.back();
        ready.pop_back();
        for (const std::uint32_t target : links[i])
            if (!--uses[target]) ready.push_back(target);
    }
    if (removed != count) bad_layout("cyclic VFE sharing graph");
    return users;
}

// Only the main rows are decoded. Appended fields and subentries stay opaque,
// and other tables may still use an equation.
std::vector<ClockRoot> voltage_clock_roots(const BiosImage& image, std::size_t base, std::uint32_t count) {
    const BitToken* token = image.token('C');
    if (!token) return {};
    if (token->version != 2 || token->size < 0x10)
        bad_layout("external sharing: unrecognized BIT C pointer layout");
    if (!image.dword(token->offset + std::size_t{0x0C})) return {};
    const std::size_t at = image.pointer('C', 0x0C);
    const Bytes header = image.span(at, 8);
    const int version = header[0];
    if (header[1] != 8 || !((version == 0x40 && header[2] == 15) || (version == 0x50 && header[2] == 23)))
        bad_layout("external sharing: unrecognized clock programming geometry");
    if ((header[4] && !header[5]) || (header[6] && !header[7]))
        bad_layout("external sharing: invalid clock programming subentry geometry");
    const std::size_t stride = header[2] + std::size_t{header[4]} * header[5] + std::size_t{header[6]} * header[7];
    const std::uint32_t rows = header[3];
    image.own(at, 8 + stride * rows, 4);
    std::vector<ClockRoot> roots;
    for (std::uint32_t i = 0; i < rows; ++i) {
        const std::size_t row = at + 8 + stride * i;
        const std::uint32_t kind = image.byte(row) & 15u;
        const std::uint32_t index =
            version == 0x50 ? image.word(row + 3) : image.byte(row + 3) | std::uint32_t{image.byte(row + 13)} << 8;
        if (kind == 0 && index == kNone) continue;
        if (kind != 1 && kind != 3) bad_layout("external sharing: unrecognized active clock programming kind");
        if (index == kNone) continue;
        if (index >= count || !image.byte(base + kEquationSize * index))
            bad_layout("external sharing: clock root does not identify an active VFE equation");
        auto root = std::find_if(roots.begin(), roots.end(), [&](const ClockRoot& r) { return r.equation == index; });
        if (root == roots.end()) root = roots.insert(roots.end(), ClockRoot{index, {}});
        root->uses.push_back({i, kind, row + 3});
    }
    return roots;
}

// ---- GP10x: inspection only ---------------------------------------------------------------------------------

void BiosDecoder::gp10x_voltage(std::size_t rail) {
    constexpr const char* source =
        "https://github.com/OE4T/linux-nvgpu/blob/302165ad4b9becb6b80e0880afb39e8433cde1a0/"
        "drivers/gpu/nvgpu/include/nvgpu/bios.h";
    // The selector bytes after a rail's boot voltage; shorter rows end early.
    struct Role {
        const char *name, *names;
    };
    static constexpr Role roles[] = {{"REL", "vfe"},          {"ALT", "vfe"},
                                     {"OV", "vfe"},           {"power", "power_equation"},
                                     {"boot", "vfe"},         {"VMIN", "vfe"},
                                     {"voltage_margin", "vfe"}, {"voltage_scale_exp_power", "power_equation"}};
    std::vector<TableShape> shapes;
    for (std::uint8_t stride = 7; stride < 13; ++stride) shapes.push_back({0x10, 5, stride});
    const BiosTable rails = table("voltage_rail", 0x68, shapes);
    const std::size_t rail_record = tables_.size() - 1;
    const int domain_hal = image_.byte(rail + 4);
    tables_[rail_record].update(
        {{"capability", "read-only"}, {"source", source}, {"domain_hal", domain_hal}, {"rows", Json::array()}});
    if (domain_hal > 1) bad_layout("unknown GP10x rail domain HAL " + std::to_string(domain_hal));
    const std::uint32_t domains = domain_hal + 1u;
    const auto note = [&](const std::string& message) { diagnose("voltage", message); };
    if (rails.count > domains) note("rail entries exceed the domains defined by the HAL");
    std::set<std::uint32_t> selected;
    for (std::uint32_t i = 0; i < std::min<std::uint32_t>(rails.count, domains); ++i) {
        const std::size_t at = rails.row(i);
        Json selectors = Json::object();
        for (std::size_t delta = 4; delta < rails.shape.stride; ++delta) {
            const Role& role = roles[delta - 4];
            const std::uint8_t index = image_.byte(at + delta);
            selectors[role.name] = {{"offset", at + delta},
                                    {"namespace", role.names},
                                    {"index", index == 0xFF ? Json() : Json(index)}};
            if (index != 0xFF && std::string(role.names) == "vfe") selected.insert(index);
        }
        tables_[rail_record]["rows"].push_back({{"index", i},
                                                {"domain", i ? "sram" : "logic"},
                                                {"offset", at},
                                                {"boot_voltage_uv", image_.dword(at)},
                                                {"selectors", std::move(selectors)}});
    }

    const std::size_t vfe = image_.pointer('P', 0x20);
    const Bytes header = image_.span(vfe, 7);
    const std::size_t header_size = 7, variable_stride = 25, stride = 24, variables = header[3], count = header[5];
    if (header[0] != 0x30 || header[1] != header_size || header[2] != variable_stride || header[4] != stride || !count)
        bad_layout("unrecognized GP10x voltage equation geometry");
    const std::size_t base = vfe + header_size + variable_stride * variables, size = base + stride * count - vfe;
    const auto owner = image_.own(vfe, size, kEquationObject);
    if (vfe < rail + rails.size && rail < vfe + size) bad_layout("voltage rail and equation tables overlap");
    // A stored bound applies to the rail only when the equation yields an
    // absolute voltage and nothing is added to it.
    std::map<std::uint32_t, double> upper_uv;
    Json equations = Json::array();
    for (const std::uint32_t index : selected) {
        const std::size_t at = base + stride * index;
        if (index >= count || !image_.byte(at)) {
            note("rail selector " + std::to_string(index) + " has no active equation");
            continue;
        }
        const std::string name = "equation " + std::to_string(index);
        const std::uint8_t type = image_.byte(at), variable = image_.byte(at + 1), next = image_.byte(at + 2);
        const int output = image_.byte(at + 23) & 15;
        equations.push_back({{"index", index},
                             {"offset", at},
                             {"type", type},
                             {"output_type", output},
                             {"variable_index", variable},
                             {"next_equation", next == 0xFF ? Json() : Json(next)}});
        Json& equation = equations.back();
        if (next != 0xFF && (next >= count || !image_.byte(base + stride * next))) {
            note(name + " has an invalid next equation");
            continue;
        }
        const std::size_t variable_at = vfe + header_size + variable_stride * variable;
        if (variable >= variables || !image_.byte(variable_at)) {
            note(name + " has an invalid variable");
            continue;
        }
        equation["variable_type"] = image_.byte(variable_at);
        if (type != 1 || (output != 2 && output != 4)) continue;  // 2: absolute, 4: a difference
        double values[5];
        for (std::size_t i = 0; i < 5; ++i) values[i] = image_.real(at + 3 + 4 * i);
        const auto [low, high, c0, c1, c2] = values;
        if (!std::all_of(values, values + 5, [](double value) { return std::isfinite(value); }) || low > high) {
            note(name + " has invalid polynomial data");
            continue;
        }
        equation.update({{"output_units", "uV"}, {"output_min", low}, {"output_max", high}});
        equation["coefficients"] = std::vector<double>{c0, c1, c2};
        if (output == 2 && next == 0xFF && low >= 0) upper_uv[index] = high;
    }
    tables_.push_back({{"name", "vfe"},
                       {"offset", vfe},
                       {"size", size},
                       {"version", header[0]},
                       {"header_size", header_size},
                       {"stride", stride},
                       {"count", count},
                       {"object_id", owner ? Json(*owner) : Json()},
                       {"capability", "read-only"},
                       {"source", source},
                       {"variable_stride", variable_stride},
                       {"variable_count", variables},
                       {"equations", std::move(equations)}});
    for (Json& row : tables_[rail_record]["rows"]) {
        Json bounds = Json::object();
        for (const char* role : {"REL", "ALT"}) {
            const Json& index = row.at("selectors").at(role).at("index");
            const auto found = index.is_null() ? upper_uv.end() : upper_uv.find(index.get<std::uint32_t>());
            bounds[role] = found == upper_uv.end() ? Json() : Json(found->second);
        }
        row["stored_upper_bounds_uv"] = std::move(bounds);
    }
}

// ---- rail equations ---------------------------------------------------------------------------------------------

void BiosDecoder::voltage() {
    const std::size_t rail = image_.pointer('P', 0x68);
    if (image_.byte(rail) == 0x10) return gp10x_voltage(rail);
    const std::size_t vfe = image_.pointer('P', 0x20);
    const std::uint32_t rails = image_.byte(rail + 3);
    if (image_.span(rail, 3) != Bytes{0x30, kRailHeader, kRailSize} || (rails != 1 && rails != 2))
        bad_layout("unrecognized rail selector layout");
    image_.own(rail, kRailHeader + kRailSize * rails);
    if (image_.span(vfe, 5) != Bytes{0x30, kVfeHeader, 29, kVariables, kEquationSize})
        bad_layout("unrecognized voltage equation layout");
    const std::size_t base = vfe + kVfeHeader + 29 * kVariables;
    const std::uint32_t count = image_.byte(vfe + 5) | std::uint32_t{image_.byte(vfe + 10)} << 8;
    if (!count || count > 4096) bad_layout("voltage equation count outside understood layout");
    image_.own(vfe, base + kEquationSize * count - vfe, kEquationObject);
    const auto active = [&](std::uint32_t index) {
        return index < count && image_.byte(base + kEquationSize * index) != 0;
    };

    // Who else uses an equation. Without a complete answer nothing that needs
    // an unshared equation is writable.
    std::optional<EquationUsers> users;
    std::optional<std::vector<ClockRoot>> clock_roots;
    std::string users_error, clock_error;
    try {
        users = voltage_equation_users(image_, vfe, base, count);
    } catch (const Error& error) {
        users_error = error.what();
    }
    try {
        clock_roots = voltage_clock_roots(image_, base, count);
    } catch (const Error& error) {
        clock_error = error.what();
    }
    struct RailRoot {
        std::uint32_t equation;
        Json record;
    };
    std::vector<RailRoot> rail_roots;
    const auto row_of = [&](std::uint32_t i) { return rail + kRailHeader + kRailSize * i; };
    for (std::uint32_t i = 0; i < rails; ++i) {
        const std::size_t row = row_of(i);
        const std::uint8_t identity = image_.byte(row + 1);
        if (image_.byte(row) != 1 || identity != i + 1) bad_layout("unrecognized rail identity");
        const auto root = [&](std::uint32_t equation, const char* role, std::size_t delta) {
            rail_roots.push_back({equation,
                                  {{"rail_index", i},
                                   {"rail_identity", identity},
                                   {"role", role},
                                   {"selector_offset", row + delta},
                                   {"equation", equation}}});
        };
        static constexpr const char* names[] = {"REL", "ALT", "OV", "VMIN", "INFO_VMIN", "unnamed"};
        for (std::size_t j = 0; j < std::size(kRailEquationWords); ++j) {
            const std::uint32_t index = image_.word(row + kRailEquationWords[j]);
            if (index == kNone) continue;
            root(index, names[j], kRailEquationWords[j]);
            if (active(index)) continue;
            users.reset();
            users_error = "rail selector does not identify an active VFE equation";
        }
        for (const std::size_t delta : kRailPossibleEquationBytes)
            if (const std::uint32_t index = image_.byte(row + delta); index != 0xFF && active(index))
                root(index, "possible_byte", delta);
    }
    const auto selections = [&](std::uint32_t index) {
        return std::count_if(rail_roots.begin(), rail_roots.end(),
                             [&](const RailRoot& root) { return root.equation == index; });
    };
    const auto clock_uses = [&](std::uint32_t index) -> const std::vector<ClockRoot::Use>* {
        for (const ClockRoot& root : *clock_roots)
            if (root.equation == index) return &root.uses;
        return nullptr;
    };
    EquationUsers dependencies;  // the reverse of users
    if (users)
        for (const auto& [target, each] : *users)
            for (const std::uint32_t user : each) dependencies[user].push_back(target);
    std::map<std::uint32_t, Json> needs;
    const auto needs_of = [&](std::uint32_t index) -> const Json& {
        Json& known = needs[index];
        if (known.is_null()) known = reachable(index, dependencies);
        return known;
    };
    const std::string incomplete = !users_error.empty() ? users_error : clock_error;
    const auto because = [](const std::string& error, const char* otherwise) {
        return error.empty() ? std::string(otherwise) : error;
    };

    VoltageRange ranges(image_, base, count);
    for (std::uint32_t i = 0; i < rails; ++i) {
        const std::string rail_name = i ? "MSVDD" : "NVVDD", key = "voltage." + std::to_string(i) + ".";
        const std::uint32_t rel_index = image_.word(row_of(i) + 13);
        const auto rel_range = ranges.of(rel_index);
        struct Role {
            const char* name;
            std::size_t delta;
        };
        for (const Role& selector : {Role{"REL", 13}, Role{"ALT", 15}, Role{"OV", 17}, Role{"INFO_VMIN", 33},
                                     Role{"VMIN", 19}}) {
            const std::string role = selector.name;
            const std::uint32_t index = image_.word(row_of(i) + selector.delta);
            if (index == kNone) continue;
            if (index >= count) bad_layout("rail selector exceeds voltage equations");
            const Equation e(image_, base, index);
            const bool rel = role == "REL", alt = role == "ALT", ov = role == "OV", info = role == "INFO_VMIN";
            const bool known = (e.type == kConstantOrQuadratic || (rel && e.type == kPolynomial)) && e.output == 2 &&
                               e.bounded() && 0 <= e.low && e.low <= e.high;
            const bool complete = users && clock_roots;
            const bool unique =
                complete && !users->count(index) && !clock_uses(index) && selections(index) == 1;
            const std::vector<std::size_t> pinned_values{e.at + 3, e.at + 7, e.at + 11};  // both clamps and c0
            const bool whole = e.c0 == std::floor(e.c0);

            Json details = {
                {"rail", rail_name},
                {"role", role},
                {"equation", index},
                {"equation_type", e.type},
                {"equation_offset", e.at},
                {"variable_index", e.variable},
                {"output_type", e.output},
                {"next_equation", e.next},
                {"shared", !unique},
                {"sharing_graph_complete", complete},
                {"sharing_graph_error", incomplete.empty() ? Json() : Json(incomplete)},
                {"external_sharing_complete", clock_roots.has_value()},
                {"external_sharing_error", clock_roots ? Json() : Json(clock_error)},
                {"sharing_scope",
                 "understood VFE edges, rail selectors, possible byte aliases and C+0C main-entry roots; other BIOS "
                 "consumers unverified"},
                {"rel_lowest_uv", rel_range ? Json(rel_range->first) : Json()},
                {"referenced_by", nullptr},
                {"clock_referenced_by", nullptr}};
            if (users) details["referenced_by"] = users->count(index) ? users->at(index) : Indices{};
            const auto use_json = [](const ClockRoot::Use& use) {
                return Json{{"entry", use.entry}, {"kind", use.kind}, {"offset", use.offset}};
            };
            if (clock_roots) {
                Json& uses = details["clock_referenced_by"] = Json::array();
                if (const auto* found = clock_uses(index))
                    for (const ClockRoot::Use& use : *found) uses.push_back(use_json(use));
            }
            if (complete) {
                const Json affected = reachable(index, *users);
                const auto is_affected = [&](std::uint32_t equation) {
                    return std::binary_search(affected.begin(), affected.end(), Json(equation));
                };
                Json affected_rails = Json::array(), affected_clocks = Json::array();
                for (const RailRoot& root : rail_roots) {
                    if (!is_affected(root.equation)) continue;
                    affected_rails.push_back(root.record);
                    affected_rails.back()["dependency_indices"] = needs_of(root.equation);
                }
                for (const ClockRoot& root : *clock_roots) {
                    if (!is_affected(root.equation)) continue;
                    for (const ClockRoot::Use& use : root.uses) {
                        Json record = use_json(use);
                        record["equation"] = root.equation;
                        record["dependency_indices"] = needs_of(root.equation);
                        affected_clocks.push_back(std::move(record));
                    }
                }
                details.update({{"dependency_indices", needs_of(index)},
                                {"affected_equation_indices", affected},
                                {"affected_rail_roots", affected_rails},
                                {"affected_clock_roots", affected_clocks}});
            }

            if (role == "VMIN") {
                // Firmware may already hold a VMIN above the conservative REL
                // bound; the runtime contract checks the limits in effect.
                const bool writable = known && e.constant() && e.next == kNone && unique && rel_range && 0 < e.c0 &&
                                      e.c0 <= kLargestUv && whole;
                add(Field(key + "VMIN", rail_name + " constant VMIN", "Voltage", e.at + 3, 'f', "uV")
                        .range(1, number(kLargestUv))
                        .stored_at(pinned_values)
                        .allow(writable, "requires exact effective VMIN readback within the current rail limits",
                               because(incomplete,
                                       "VMIN is not an understood unshared constant with a complete REL chain"))
                        .with(std::move(details)));
                continue;
            }

            const bool constant = known && e.type == kConstantOrQuadratic && e.constant();
            const bool pinned = constant && (alt || ov);
            bool writable = known && !info && !pinned && users && selections(index) == 1;
            if (rel) {
                // The driver's copy of the clamp can be checked only for a
                // complete polynomial with whole-microvolt bounds.
                writable = known && e.type == kPolynomial && complete && e.low == std::floor(e.low) &&
                           e.high == std::floor(e.high) && 0 < e.high && e.high <= kLargestUv;
                Json clamp;
                if (writable) {
                    const Terms run = terms_of(image_, e.at);
                    Json variables = Json::array(), coefficients = Json::array();
                    for (std::size_t j = run.first; j < run.end(); ++j) {
                        const std::size_t at = base + kEquationSize * count + kTermSize * j;
                        const std::uint8_t type = image_.byte(at);
                        const std::uint32_t value = type == kLiteral    ? image_.dword(at + 1)
                                                    : type == kVariable ? image_.byte(at + 1)
                                                                        : image_.word(at + 1);
                        (j < run.first + run.variables ? variables : coefficients)
                            .push_back({{"type", type}, {"value", value}});
                    }
                    clamp = {{"index", index},
                             {"lower_uv", number(e.low)},
                             {"before_uv", number(e.high)},
                             {"next_index", e.next},
                             {"variable", e.variable},
                             {"output_type", e.output},
                             {"variables", variables},
                             {"coefficients", coefficients}};
                }
                details["upper_clamp_binding"] = clamp;
                details["whole_uv"] = true;
            }
            std::string reason;
            if (pinned) reason = "pinned constant: use the compound ALT addend or OV constant field";
            else if (!users_error.empty()) reason = users_error;
            else if (rel && !clock_error.empty()) reason = clock_error;
            else if (rel && !writable) reason = "requires a complete type7 voltage-clamp binding";
            else if (writable)
                reason = "equation clamp only; unchanged coefficients and chained equations can still limit the "
                         "evaluated voltage";
            else if (info) reason = "runtime role of rail selector 33 is unverified";
            else reason = "unrecognized or aliased rail equation";
            add(Field(key + role + ".maximum",
                      rail_name + (info ? " unclassified rail equation ceiling" : " " + role + " equation ceiling"),
                      "Voltage", e.at + 7, 'f', "uV")
                    .range(std::isfinite(e.low) && e.low > 0 ? Json(e.low) : Json(0), number(kLargestUv))
                    .allow(writable, reason, reason)
                    .with(details));
            if (rel) {
                const std::string detail =
                    "initial input is the stored upper bound; selecting this sets both equation head bounds to the "
                    "entered value while preserving coefficients and the next equation. Linked tails, rail offsets and "
                    "device rounding mean the final reported REL can differ";
                details["explicit_selection"] = true;
                details["detail"] = detail;
                add(Field(key + "REL.value", rail_name + " fixed REL equation bounds", "Voltage", e.at + 7, 'f', "uV")
                        .range(1, number(kLargestUv))
                        .stored_at({e.at + 3, e.at + 7}, false)
                        .allow(writable, detail, reason)
                        .with(std::move(details)));
            } else if (alt || ov) {
                const bool linked = alt && e.next == rel_index && rel_range;
                const int minimum = alt ? 0 : 1;
                const bool bounded = constant && unique && (linked || (ov && e.next == kNone)) && minimum <= e.c0 &&
                                     e.c0 <= kLargestUv && whole;
                const char* kind = alt ? "addend" : "constant";
                details["whole_uv"] = true;
                details["constant_kind"] = kind;
                details["rel_equation"] = rel_index;
                add(Field(key + role + "." + kind, rail_name + (alt ? " ALT constant addend" : " OV constant"),
                          "Voltage", e.at + 3, 'f', "uV")
                        .range(minimum, number(kLargestUv))
                        .stored_at(pinned_values)
                        .allow(bounded,
                               linked ? "constant added to the complete REL equation; requires exact loaded-equation "
                                        "readback"
                                      : "absolute terminal constant; requires exact loaded-equation readback",
                               because(incomplete,
                                       "requires an unshared pinned constant linked to REL (ALT) or terminal (OV)"))
                        .with(std::move(details)));
            }
        }
    }
}

}  // namespace druta::ui::overrides
