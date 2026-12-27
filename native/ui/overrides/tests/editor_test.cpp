// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The editor from the first read to a prepared receipt: against one fake GPU
// whose driver answers every part of a read, and with hand-made fields where
// only the drafts matter.
#include "overrides/editor.h"

#include <algorithm>
#include <functional>
#include <map>

#include "bios_fixture.h"
#include "overrides/registry.h"
#include "overrides/voltage_requests.h"
#include "rm_fixture.h"
#include "voltage_fixture.h"

using namespace druta::ui;
using namespace druta::ui::overrides;
using namespace druta::ui::overrides::fixture;

namespace {

constexpr const char *kSlot = "0000:01:00.0", *kMaximum = "power.2.maximum", *kOv = "voltage.0.OV.constant",
                     *kSpeedo = "registry.RMHwSpeedoOverride", *kCache = "flag.perf_limits.cache",
                     *kStates = "pstate.pstates.all_editable", *kSmooth = "clockvf.clock_vf.smoothening";
const std::string kStartup = std::string("startup.") + kStartupField;

struct Gpu : Host {
    VoltageRig voltage;
    fake::Card& card = voltage.card;
    fake::RmDriver driver{card, fake::policy_abi("modern"), {{2, {33, 0, 0, 100000, 360000, 450000}}}};
    Bytes image = voltage_rom().bytes();
    std::map<std::uint32_t, Bytes> interfaces, controls;  // what the driver answers; an absent one fails
    Json values = Json::object();
    std::string broken;  // why resolve() fails
    std::filesystem::path folder = std::filesystem::temp_directory_path() / ("druta-editor-" + new_id());

    Gpu() {
        std::filesystem::create_directories(folder);
        // One clock that P0 can offset and P8 cannot.
        for (const bool native : {true, false}) {
            const std::uint32_t version = native ? 0x23D98 : 0x31CF8;
            Bytes& table = interfaces[native ? 0xC5DDF56E : 0x6FF81213];
            table = Bytes(version & 0xFFFF);
            const std::uint32_t header[] = {version, 1, 2, 1, 0};
            for (std::size_t i = 0; i < 5; ++i) put32(table, 4 * i, header[i]);
            put32(table, 24, 1);
            put32(table, 28 + 4, native ? 2 : 1);
            put32(table, 28 + 8, 1);
            const std::size_t p8 = 20 + (native ? 968 : 456);
            put32(table, p8, 8);
            put32(table, p8 + 12, native ? 2 : 1);
        }
        Bytes& domains = interfaces[0x1B46D4CC] = Bytes(0x188);
        put32(domains, 0, 0x20188);
        for (std::size_t i = 0; i < 32; ++i) {
            put32(domains, 8 + 12 * i, i ? 32 : 0);
            put32(domains, 12 + 12 * i, i == 0);
            put32(domains, 16 + 12 * i, 100);
        }
        // The speedo model of the core.
        Bytes &info = interfaces[0xB9DA41D6] = Bytes(0x2B9568), &control = interfaces[0x5D387298] = Bytes(0x9FC8);
        put32(info, 0, 0x2F9568);
        put32(control, 0, 0x29FC8);
        for (Bytes* mask : {&info, &control}) (*mask)[4 + 17 / 8] = 1 << 17 % 8;
        const std::size_t row = 17 * 0x2BC0, peer = 17 * 0xA0;
        put32(info, row + 0x128, 13);
        put32(control, peer + 0x68, 13);
        put_f32(control, peer + 0x6C, 1800);
        put_f32(control, peer + 0x70, 2200);
        for (const std::size_t at : {0x24C, 0x268, 0x244, 0x264}) put32(info, row + at, 2000);
        info[row + 0x260] = info[row + 0x77D] = 1;
        // The performance limits with their flags, and the VF policy.
        Bytes &limits = controls[0x2080A022] = Bytes(0x7A8C), &flags = controls[0x2080A024] = Bytes(0x16850);
        limits[0] = flags[0] = 0x21;
        limits[4] = flags[4] = 1 << 4;
        limits[0x288 + 0x3C * 4] = flags[0x50 + 0xB4 * 4] = 6;
        std::memcpy(&limits[0x288 + 0x3C * 4 + 2], "LIMIT", 6);
        flags[0x4D] = 1;
        Bytes& vf = controls[0x2080901B] = Bytes(0x3C, 0xA5);
        vf[0] = 0xFF;
        put32(vf, 4, 0);
        put32(vf, 8, 0);
        vf[12] = vf[13] = vf[0x38] = 0;
        vf[0xA] = vf[0xB] = 1;

        for (const auto& item : interfaces) {
            const std::uint32_t id = item.first;
            card.nvapi[id] = fake::bind<int(void*, void*)>([this, id](void*, void* data) {
                const auto found = interfaces.find(id);
                if (found == interfaces.end()) return -1;
                if (std::memcmp(data, found->second.data(), 4) != 0) return -9;
                std::copy(found->second.begin(), found->second.end(), static_cast<std::uint8_t*>(data));
                return 0;
            });
        }
        card.nvapi[0xFC13EE11] = fake::bind<int(void*, void*)>([this](void*, void* data) {
            if (image.empty()) return -1;
            struct {
                fake::u32 version, size;
                std::uint8_t* buffer;
            } packet;
            std::memcpy(&packet, data, sizeof(packet));
            std::copy(image.begin(), image.end(), packet.buffer);
            packet.size = static_cast<fake::u32>(image.size());
            std::memcpy(data, &packet, sizeof(packet));
            return 0;
        });
        voltage.limiting[0] = 2;
        voltage.describe_rails();
        voltage.constant(2, 1200000, 0xFFFF);
        const auto policies = driver.wire.escape;
        driver.wire.escape = [this, policies](fake::u32* words, std::size_t count, const auto& request) -> long {
            const bool rails = words[14] >> 8 == 0x2080B2 || (words[14] & ~3u) == 0x2080A0B4;
            if (rails) return voltage.transport.escape(words, count, request);
            if (words[14] >> 8 == 0x2080A6) return policies(words, count, request);
            const auto answer = controls.find(words[14]);
            if (answer == controls.end()) return -1;
            std::copy(answer->second.begin(), answer->second.end(), reinterpret_cast<std::uint8_t*>(words + 17));
            words[11] = 1;
            return 0;
        };
        for (const std::uint32_t getter : {0x4D2C0A9Cu, 0xA59BE705u})
            card.nvapi[getter] = fake::bind<int(void*, void*)>([](void*, void*) { return -1; });
        card.open();
    }
    ~Gpu() override {
        std::error_code ignored;
        std::filesystem::remove_all(folder, ignored);
    }

    std::filesystem::path directory() override { return folder; }
    void save(const std::filesystem::path&, const Json&) override {}
    Target resolve(dc_gpu*) override {
        if (!broken.empty()) fail(broken);
        return {kSlot, "PCI\\VEN_10DE&DEV_1E02&SUBSYS_12A010DE&REV_A1\\4&1", "SYSTEM\\Class\\0001"};
    }
    Json registry(const Target&) override { return values; }
    void write_registry(const Target&, const Json&, const Json&) override { fail("The editor never writes"); }
    Snapshot observe(const Json&, const std::vector<std::string>&) override { fail("The editor starts no process"); }
    Restart restart(const Target&) override { fail("The editor never restarts a GPU"); }
    Json replay(const Target&, const Json&, const std::string&) override { fail("The editor never writes"); }
    void pause(unsigned) override {}
};

bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }
bool lists(const std::vector<std::string>& lines, const std::string& part) {
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) { return contains(line, part); });
}

// ---- hand-made fields ------------------------------------------------------------------------------------

Json field(const char* key, const char* units, const Json& current, const Json& low, const Json& high,
           Json more = Json::object()) {
    Json record = {{"key", key}, {"label", key}, {"group", "Power / current"}, {"units", units}, {"current", current},
                   {"minimum", low}, {"maximum", high}, {"capability", "editable"}, {"reason", ""}, {"encoding", "I"},
                   {"scale", 1}, {"mask", nullptr}, {"raw", current}};
    record.update(more);
    return record;
}
EditorData bios_data(std::vector<Json> fields) {
    EditorData data;
    data.slot = kSlot;
    data.fields_read = true;
    data.inspection = {{"sha256", "image"}, {"fields", std::move(fields)}, {"diagnostics", Json::array()}};
    return data;
}
Json receipt_for(const Json& edit) {
    Json receipt = {{"path", "undo.json"}, {"target", {{"slot", kSlot}}}, {"before_image_sha256", "image"}};
    receipt.update(edit);
    return receipt;
}
void preview(Editor& editor) {
    const Json receipt = receipt_for(editor.edit());
    editor.begin(Editor::State::preparing);
    editor.set_prepared(receipt);
}
struct Typed {
    const char *text;
    Json value;           // null: refused, or no change
    const char* problem;  // part of the explanation
};
void check_typed(const Json& record, std::initializer_list<Typed> table) {
    Editor editor;
    editor.set_data(bios_data({record}));
    EditorField* field = editor.find(record["key"]);
    REQUIRE(field && field->editable);
    for (const Typed& typed : table) {
        editor.set_text(*field, typed.text);
        const std::string where = std::string("\"") + typed.text + "\" gives ";
        CHECK_EQ(where + field->value.dump(), where + typed.value.dump());
        if (*typed.problem ? !contains(field->problem, typed.problem) : !field->problem.empty())
            CHECK_EQ(where + field->problem, where + typed.problem);
        CHECK_EQ(editor.can_preview(), !typed.value.is_null());
    }
}
constexpr const char *kNumber = "Enter a number", *kFloat = "float32";

}  // namespace

// ---- one read, one edit, one preview ------------------------------------------------------------------------

TEST(editor_turns_drafts_of_every_kind_into_a_prepared_receipt) {
    Gpu gpu;
    Editor editor;
    CHECK(!editor.can_preview() && !editor.can_apply() && !editor.can_restore());
    editor.begin(Editor::State::reading);
    editor.set_data(read_editor(gpu.card.gpu, gpu));
    std::size_t fields = 0;
    for (const EditorSection& section : editor.sections()) fields += section.fields.size();
    CHECK_EQ(editor.status(), "Read " + std::to_string(fields) + " fields from 0000:01:00.0.");
    CHECK(editor.status_ok() && !editor.edited() && !editor.can_preview());

    EditorField *power = editor.find(kMaximum), *ov = editor.find(kOv), *speedo = editor.find(kSpeedo),
                *cache = editor.find(kCache), *states = editor.find(kStates), *smooth = editor.find(kSmooth),
                *startup = editor.find(kStartup);
    REQUIRE(power && ov && speedo && cache && states && smooth && startup);
    CHECK_EQ(power->stored, "450 W");
    CHECK_EQ(ov->stored, "1200 mV");
    CHECK_EQ(speedo->stored, "2000 model value");
    CHECK_EQ(cache->stored, "enabled");
    CHECK_EQ(states->stored, "disabled");
    CHECK_EQ(startup->stored, "not set");
    CHECK(contains(speedo->detail, "Raw hardware: 2000;") && contains(startup->detail, "REL offset"));

    editor.set_text(*ov, "1175");
    editor.set_text(*speedo, "1900");
    editor.set_flag(*cache, false);
    editor.set_flag(*states, true);
    editor.set_flag(*smooth, false);
    editor.set_choice(*startup, 1);
    const Json wanted = {{"changes", {{kOv, 1175000}}},
                         {"named_changes", {{"RMHwSpeedoOverride", 1900}}},
                         {"flag_changes", {{"perf_limits.cache", false}}},
                         {"pstate_changes", {{"pstates.all_editable", true}}},
                         {"clock_vf_changes", {{"clock_vf.smoothening", false}}},
                         {"startup_changes", {{kStartupField, true}}}};
    CHECK_EQ(editor.edited(), 6u);
    CHECK_EQ(editor.edit().dump(), wanted.dump());

    // Each kind alone passes the real preparation, and so do several together.
    for (const auto& group : wanted.items()) {
        for (EditorField* one : {ov, speedo, cache, states, smooth, startup}) editor.reset(*one);
        CHECK(editor.edit().empty() && !editor.can_preview());
        const std::string name = group.key();
        if (name == "changes") editor.set_text(*ov, "1175");
        if (name == "named_changes") editor.set_text(*speedo, "1900");
        if (name == "flag_changes") editor.set_flag(*cache, false);
        if (name == "pstate_changes") editor.set_flag(*states, true);
        if (name == "clock_vf_changes") editor.set_flag(*smooth, false);
        if (name == "startup_changes") editor.set_choice(*startup, 1);
        CHECK(editor.can_preview());
        const Json edit = editor.edit();
        editor.begin(Editor::State::preparing);
        editor.set_prepared(prepare(gpu.card.gpu, edit, gpu));
        CHECK_EQ(editor.status(), "Preview ready. Registry settings have not changed.");
        CHECK(editor.can_apply());
    }
    for (EditorField* one : {speedo, cache, smooth}) editor.reset(*one);
    editor.reset(*startup);
    editor.set_text(*speedo, "1900");
    editor.set_flag(*cache, false);
    editor.set_flag(*smooth, false);
    const Json edit = editor.edit();
    editor.begin(Editor::State::preparing);
    editor.set_prepared(prepare(gpu.card.gpu, edit, gpu));
    CHECK(editor.can_apply());
    const auto& summary = editor.summary();
    CHECK(lists(summary, ": 2000 -> 1900 model value"));
    CHECK(lists(summary, "Cache limit-conversion results: enabled -> disabled"));
    CHECK(lists(summary, "Enforce VF curve smoothing: enabled -> disabled"));
    CHECK(lists(summary, "Disabling either VF check also changes a derived VF processing mode."));
    CHECK(lists(summary, "GPU restart required. Undo saved before applying."));
    CHECK(lists(summary, "Receipt: " + gpu.folder.u8string()));
}

TEST(editor_shows_what_it_could_read) {
    struct Break {
        const char *name, *key;  // the part, and a field that is lost with it
        std::function<void(Gpu&)> with;
    };
    const Break breaks[] = {
        {"BIOS fields", kMaximum, [](Gpu& gpu) { gpu.image.clear(); }},
        {"Model inputs", kSpeedo, [](Gpu& gpu) { gpu.interfaces.erase(0xB9DA41D6); }},
        {"Driver flags", kCache, [](Gpu& gpu) { gpu.controls.erase(0x2080A024); }},
        {"All-P-state editability", kStates, [](Gpu& gpu) { gpu.interfaces.erase(0xC5DDF56E); }},
        {"VF policy flags", kSmooth, [](Gpu& gpu) { gpu.controls.erase(0x2080901B); }},
    };
    for (const Break& broken : breaks) {
        Gpu gpu;
        Editor first, again;
        again.set_data(read_editor(gpu.card.gpu, gpu));
        broken.with(gpu);
        const EditorData data = read_editor(gpu.card.gpu, gpu);
        first.set_data(data);
        again.set_data(data);
        for (const Break& other : breaks) {
            CHECK_EQ(first.find(other.key) != nullptr, other.key != broken.key);
            CHECK(again.find(other.key));  // what an earlier read established stays
        }
        CHECK(!first.status_ok() && contains(first.status(), std::string(broken.name) + ": "));
        CHECK(!again.status_ok() && contains(again.status(), "Previous values retained where refresh failed: "));
    }
    // Most GPUs have no startup adjustment: a remark, not a failure.
    Gpu gpu;
    gpu.voltage.control_get_status = -104;
    Editor editor;
    editor.set_data(read_editor(gpu.card.gpu, gpu));
    CHECK(!editor.find(kStartup) && editor.find(kMaximum) && editor.find(kSmooth));
    CHECK(editor.status_ok() && lists(editor.notes(), "Startup REL adjustment: "));
}

TEST(editor_finds_the_saved_transaction_without_reading_fields) {
    Gpu gpu;
    Editor editor;
    editor.set_data(read_recovery(gpu.card.gpu, gpu));
    CHECK(editor.sections().empty() && !editor.can_restore() && editor.status().empty());
    CHECK_EQ(editor.data().slot, kSlot);

    // Windows no longer maps the GPU: its slot is still known, and nothing else is claimed.
    gpu.broken = "Windows has no such device";
    const EditorData data = read_editor(gpu.card.gpu, gpu);
    editor.set_data(data);
    CHECK_EQ(editor.data().slot, kSlot);
    CHECK(!editor.status_ok() && contains(editor.status(), "Windows has no such device"));
    editor.set_data(read_editor(nullptr, gpu));
    CHECK(contains(editor.status(), "No GPU is selected"));

    EditorData saved;
    saved.slot = kSlot;
    saved.receipt = {{"id", "old"}, {"state", "active"}};
    editor.set_data(saved);
    CHECK(editor.can_restore() && !editor.can_apply());
    CHECK_EQ(editor.status(), "Saved override transaction: active");
    editor.begin(Editor::State::launching);
    CHECK(!editor.can_restore());
    editor.set_error("no permission");
    CHECK_EQ(editor.status(), "Could not start override helper: no permission");
    CHECK(editor.can_restore());
}

// ---- drafts ----------------------------------------------------------------------------------------------------

TEST(editor_checks_typed_numbers) {
    check_typed(field("w", "mW", 450000, 100000, 600000),
                {{"500", 500000, ""},
                 {" +500.5\t", 500500, ""},
                 {"5e2", 500000, ""},
                 {"450", nullptr, ""},
                 {"450.0", nullptr, ""},
                 {"100", 100000, ""},
                 {"600", 600000, ""},
                 {"99.999", nullptr, "Allowed: 100 to 600 W."},
                 {"600.001", nullptr, "Allowed: 100 to 600 W."},
                 {"-500", nullptr, "Allowed: "},
                 {"500.0005", nullptr, "steps of 0.001 W"},
                 {"", nullptr, kNumber},
                 {"  ", nullptr, kNumber},
                 {"500 W", nullptr, kNumber},
                 {"500,5", nullptr, kNumber},
                 {"0x1F4", nullptr, kNumber},
                 {"+-500", nullptr, kNumber},
                 {"nan", nullptr, kNumber},
                 {"inf", nullptr, kNumber},
                 {"-inf", nullptr, kNumber},
                 {"1e999", nullptr, kNumber},
                 {"1e300", nullptr, "Allowed: "}});
    check_typed(field("percent", "%", 50, 0, 100, {{"scale", 10}, {"encoding", "H"}}),
                {{"50.5", 50.5, ""}, {"50.55", nullptr, "steps of 0.1 %"}, {"0", 0, ""}});
    check_typed(field("voltage", "uV", 900000, 0, 2000000, {{"encoding", "f"}}),
                {{"900.5", 900500, ""}, {"900.0001", nullptr, kFloat}, {"0.0005", 0.5, ""}});
    check_typed(field("addend", "uV", 25000, 0, 2000000, {{"encoding", "f"}, {"whole_uv", true}}),
                {{"30", 30000, ""}, {"0.0005", nullptr, "steps of 0.001 mV"}});
    check_typed(field("offset", "MHz", 90, -500, 500, {{"encoding", "i"}, {"scale", 1000}, {"factory_effective", true}}),
                {{"-15", -15, ""}, {"15.5", nullptr, "steps of 1 MHz"}});
    // The widest stored integers stay exact; an unknown range accepts nothing.
    check_typed(field("wide", "Hz", 1, 0, 4294967295u),
                {{"4294967295", 4294967295u, ""}, {"4294967296", nullptr, "Allowed: 0 to 4294967295 Hz."}});
    check_typed(field("unknown", "mA", 5000, 0, nullptr), {{"6", nullptr, "allowed range of this field is unknown"}});
}

TEST(editor_sends_nothing_the_user_did_not_change) {
    std::vector<Json> fields;
    // Values that do not survive a division and a multiplication by 1000 are still unchanged.
    for (const int stored : {1001, 1003, 1005, 450001, 4099999})
        fields.push_back(field(("p" + std::to_string(stored)).c_str(), "mW", stored, 0, 5000000));
    fields.push_back(field("on", "bool", true, 0, 1, {{"mask", 1}}));
    const Json fixed = {{"encoding", "f"}, {"explicit_selection", true}, {"upper_clamp_binding", {{"lower_uv", 900000}}}};
    fields.push_back(field("clamp", "uV", 1120000, 1, 2000000, fixed));
    Editor editor;
    editor.set_data(bios_data(fields));
    CHECK(editor.edit().empty() && !editor.can_preview());
    CHECK_EQ(editor.find("p1001")->stored, "1.001 W");

    EditorField& on = *editor.find("on");
    editor.set_flag(on, false);
    editor.set_flag(on, true);
    CHECK(editor.edit().empty());

    // Selecting is the change: the current value may be sent, and its text matters only then.
    EditorField& clamp = *editor.find("clamp");
    CHECK_EQ(clamp.stored, "900..1120 mV");
    editor.set_text(clamp, "words");
    CHECK(editor.edit().empty() && !editor.problems());
    editor.set_selected(clamp, true);
    CHECK_EQ(editor.problems(), 1u);
    editor.set_text(clamp, "1120");
    CHECK_EQ(editor.edit().dump(), R"({"changes":{"clamp":1120000}})");
    preview(editor);
    CHECK(lists(editor.summary(), "clamp: bounds 900..1120 -> 1120..1120 mV"));
    editor.set_selected(clamp, false);
    CHECK(editor.edit().empty() && editor.preview().is_null());
}

TEST(editor_respects_what_a_field_allows) {
    const Json flag{{"mask", 1}}, off{{"mask", 1}, {"disable_only", true}};
    Json locked = field("locked", "mW", 1000, 0, 5000, {{"capability", "read-only"}, {"reason", "not bound"}});
    Editor editor;
    editor.set_data(bios_data({locked, field("unread", "mW", nullptr, 0, 5000), field("free", "bool", false, 0, 1, flag),
                               field("idle.on", "bool", true, 0, 1, off), field("idle.off", "bool", false, 0, 1, off)}));
    for (const char* key : {"locked", "unread"}) {
        EditorField& one = *editor.find(key);
        CHECK(!one.editable);
        editor.set_text(one, "2");
        CHECK(one.value.is_null() && editor.edit().empty());
    }
    CHECK_EQ(editor.find("locked")->reason, "not bound");
    CHECK_EQ(editor.find("unread")->stored, "unavailable");
    editor.set_flag(*editor.find("free"), true);
    editor.set_flag(*editor.find("idle.on"), false);
    CHECK_EQ(editor.edit().dump(), R"({"changes":{"free":true,"idle.on":false}})");
    editor.set_flag(*editor.find("idle.off"), true);
    CHECK(contains(editor.find("idle.off")->problem, "is unverified") && !editor.can_preview());
    bool refused = false;
    try {
        editor.edit();
    } catch (const Error&) {
        refused = true;
    }
    CHECK(refused);
}

TEST(editor_drops_a_preview_that_no_longer_fits) {
    const EditorData data = bios_data({field("a", "mW", 1000, 0, 5000), field("b", "mW", 2000, 0, 5000)});
    Editor editor;
    editor.set_data(data);
    EditorField &a = *editor.find("a"), &b = *editor.find("b");
    editor.set_text(a, "2");
    const Json receipt = receipt_for(editor.edit());
    const auto answer = [&](const Json& prepared) {
        editor.begin(Editor::State::preparing);
        CHECK(editor.busy() && !editor.can_preview() && !editor.can_apply());
        editor.set_prepared(prepared);
        CHECK(!editor.busy());
        return editor.can_apply();
    };
    CHECK(answer(receipt));
    CHECK_EQ(editor.summary().front(), "a: 1 -> 2 W");
    editor.set_text(b, "3");
    CHECK(!editor.can_apply() && editor.preview().is_null() && editor.summary().empty() && editor.can_preview());
    CHECK(!answer(receipt));  // it was prepared for another draft
    CHECK(contains(editor.status(), "Values changed while the preview was prepared"));
    editor.reset(b);
    CHECK(answer(receipt));

    Json other = receipt;
    other["target"]["slot"] = "0000:02:00.0";
    CHECK(!answer(other) && contains(editor.status(), "The selected GPU changed"));
    other = receipt;
    other["before_image_sha256"] = "another image";
    CHECK(!answer(other) && contains(editor.status(), "The running BIOS changed"));
    other = receipt;
    other["flag_changes"] = {{"perf_limits.cache", false}};
    CHECK(!answer(other));
    editor.set_prepared(receipt);  // nobody asked for it
    CHECK(!editor.can_apply());

    editor.begin(Editor::State::preparing);
    editor.set_error("Broken");
    CHECK(!editor.can_apply() && editor.can_preview() && !editor.status_ok());
    CHECK_EQ(editor.status(), "Could not prepare overrides: Broken");
    // A helper that did not start changed nothing, so the preview may be applied again.
    CHECK(answer(receipt));
    editor.begin(Editor::State::launching);
    editor.set_error("Cancelled");
    CHECK(editor.can_apply());

    editor.set_data(data);
    CHECK(!editor.can_apply() && editor.edit().empty());
    preview(editor);
    EditorData next = data;
    next.slot = "0000:02:00.0";
    next.fields_read = false;
    editor.set_data(next);
    CHECK(editor.sections().empty() && !editor.can_apply());
}

// ---- words ------------------------------------------------------------------------------------------------------

TEST(editor_explains_what_a_receipt_moves_and_checks) {
    const auto notes = [](Json receipt) { return receipt_notes(receipt); };
    CHECK(notes(Json::object()).empty());
    CHECK(notes({{"clock_vf_changes", {{"clock_vf.smoothening", true}}}}).empty());
    const Json coupled = {{"policy", 2}, {"mode", "rated-maximum"}, {"unit", "mW"},
                          {"before_bounds", {{"maximum", 360000}}}, {"after_bounds", {{"maximum", 400000}}}};
    const auto policies = notes({{"policy_contracts", {{"power.2.default", coupled}, {"power.2.minimum", coupled}}}});
    CHECK_EQ(policies.size(), 1u);
    CHECK(lists(policies, "Policy 2 active maximum: 360 -> 400 W (follows the default limit)."));

    const auto controller = [](bool supported, unsigned mask) {
        return Json{{"available", true}, {"supported", supported}, {"states_available", supported},
                    {"configured_pstate_mask", supported ? Json(mask) : Json()}};
    };
    const Json lost = controller(false, 0),
               before = {{"9", controller(true, 0x101)}, {"10", controller(true, 0x100)}, {"11", lost}},
               after = {{"9", controller(true, 1)}, {"10", lost}, {"11", lost}};
    const auto difr = notes(
        {{"lpwr_contracts", {{"schema", 1}, {"before", {{"controllers", before}}}, {"after", after}}}});
    CHECK(lists(difr, "DFPR: configured P-states P0/P8 -> P0; support retained."));
    CHECK(lists(difr, "MS DIFR SW-ASR: configured P-states P8 -> unavailable; support removed."));
    CHECK(lists(difr, "MS DIFR CG: configured P-states unavailable -> unavailable; support unavailable."));
    CHECK(lists(difr, "physical residency and power savings remain unmeasured"));
    CHECK(lists(notes({{"voltage_contracts", {{"rail", 1}}}}), "voltage-step rounding triggers undo"));
    CHECK(lists(notes({{"rated_clock_contracts", {{"row", 1}}}}), "Rated clocks are metadata"));
    CHECK(lists(notes({{"voltage_rel_contracts", {{"rail", 1}}}, {"changes", {{"voltage.0.REL.value", 1}}}}),
                "A fixed-bounds selection sets both bounds equal"));
}

TEST(editor_filters_and_translates_fields) {
    EditorData data = bios_data({field("power.0.maximum", "mW", 1000, 0, 5000),
                                 field("power.1.maximum", "mW", 1000, 0, 5000)});
    data.inspection["fields"][1]["group"] = "Fans";
    Editor editor;
    editor.set_data(data);
    const auto shown = [&](const char* filter) {
        editor.set_filter(filter);
        std::size_t count = 0;
        for (const EditorSection& section : editor.sections()) count += section.shown.size();
        return count;
    };
    CHECK_EQ(shown(""), 2u);
    CHECK_EQ(shown("MAXIMUM"), 2u);
    CHECK_EQ(shown("power.1"), 1u);
    CHECK_EQ(shown("fans"), 1u);
    CHECK_EQ(shown("nothing"), 0u);

    // Another language names the problem of a draft and the section again.
    editor.set_text(*editor.find("power.0.maximum"), "x");
    const std::string english = editor.find("power.0.maximum")->problem;
    const Language before = ui_language();
    set_ui_language(Language::portuguese);
    editor.sync_language();
    CHECK(editor.find("power.0.maximum")->problem != english);
    CHECK_EQ(shown(tr("Fans")), 1u);
    CHECK(tr("Fans") != std::string("Fans"));
    set_ui_language(before);
    editor.sync_language();
    CHECK_EQ(editor.find("power.0.maximum")->problem, english);
}
