// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This editor and the weight, power and clock overrides both append romOverride
// records to the driver key, and the driver stops reading at a missing number. A
// GPU has one of them at a time; a PC that already has both gets out of it in the
// reverse order, whatever an earlier version left behind.
#include "machine.h"
#include "power_weight_receipt.h"
#include "test.h"
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)  // strcpy into the fixture's fixed fields
#endif
#include "tests/maxwell_power_receipt_fixture.h"
#ifdef _MSC_VER
#pragma warning(pop)
#endif

using namespace druta::ui::overrides;
using namespace druta::ui::overrides::fixture;

namespace {

constexpr const char* kWeights = "an override of the board power maximum";
constexpr const char* kOtherImage = "the running BIOS image differs from the one saved before this change";

// A machine whose GPU can also have an override of the other kind: its receipt and its record.
struct Shared : Machine {
    druta::ui::PowerWeightCapture capture = druta::ui::test::maxwell_power_receipt_capture();
    const std::size_t patched = bios.size() - 1;  // the byte that the other override changes

    Shared() {
        capture.identity.slot = capture.windows->slot = kSlot;
        std::snprintf(capture.adapter.slot, sizeof(capture.adapter.slot), "%s", kSlot);
        std::snprintf(capture.target.slot, sizeof(capture.target.slot), "%s", kSlot);
        target.instance_id = capture.windows->instance_id;
    }
    std::wstring store() const { return (folder / "power-weights").wstring(); }
    druta::ui::PowerWeightReceipt weight_receipt() const {
        return druta::ui::make_maxwell_power_receipt(capture, {5, 330000, 350000});
    }
    druta::ui::PowerWeightReceipt add_receipt() {
        const auto receipt = weight_receipt();
        druta::ui::create_weight_receipt(store(), receipt);
        return receipt;
    }
    void clear(druta::ui::PowerWeightReceipt receipt) {
        receipt.phase = "removed";
        druta::ui::save_weight_receipt(store(), receipt);
        CHECK(druta::ui::clear_active_weight_receipt(store(), receipt));
    }
    Json record() const {
        Bytes raw{0x12, 0x34, 0x56, 0x78, 0x9A, 0, 0, 0, 0, 1, static_cast<std::uint8_t>(bios[patched] ^ 0x55)};
        put32(raw, 5, static_cast<std::uint32_t>(patched));
        return {{"type", kBinary}, {"value", hex(raw)}};
    }
    // As an earlier version did it: whatever else is in the registry.
    druta::ui::PowerWeightReceipt add_weights(const char* name) {
        std::filesystem::path pointer;
        for (const auto& file : std::filesystem::directory_iterator(directory()))
            if (file.path().filename().u8string().rfind("active-", 0) == 0) pointer = file.path();
        const auto aside = folder / "aside.json";
        if (!pointer.empty()) std::filesystem::rename(pointer, aside);
        const auto receipt = add_receipt();
        if (!pointer.empty()) std::filesystem::rename(aside, pointer);
        values[name] = record();
        boot();
        return receipt;
    }
    void remove_weights(const char* name, const druta::ui::PowerWeightReceipt& receipt) {
        values.erase(name);
        boot();
        clear(receipt);
    }
    std::string next_edit() { return refusal([&] { prepare(card.gpu, kPowerEdit, *this); }); }
    bool untouched() const { return !count("write") && !count("restart") && !count("replay") && !count("point"); }
    bool nothing_active() { return active_receipt(*this, target).is_null(); }
};

}  // namespace

TEST(writer_editor_refuses_while_the_other_kind_is_active) {
    Shared machine;
    const Original original(machine);
    const Json before = prepare(machine.card.gpu, kPowerEdit, machine);  // a preview from before
    const auto weights = machine.add_receipt();
    machine.quiet();
    const std::string refused = machine.next_edit();
    CHECK(contains(refused, kWeights) && contains(refused, "Remove it before"));
    CHECK_EQ(order_conflict(before, false, machine), refused);
    CHECK(machine.log.empty());
    CHECK(refusal([&] { prepare(machine.card.gpu, {{"clock_vf_changes", {{"clock_vf.smoothening", false}}}}, machine); }) ==
          refused);

    // The helper finds it too, before it changes anything.
    const Json result = machine.run(before);
    CHECK_EQ(result["state"], "failed");
    CHECK_EQ(result["message"], refused);
    CHECK(machine.untouched() && machine.nothing_active() && original.in(machine, true));

    machine.clear(weights);
    CHECK_EQ(order_conflict(before, false, machine), "");
    CHECK_EQ(state_of(machine.run(prepare(machine.card.gpu, kPowerEdit, machine))), "active");
}

TEST(writer_editor_ignores_the_overrides_of_other_gpus) {
    Shared machine;
    // Another card that was in this slot before, and the same model in another slot.
    machine.capture.windows->instance_id += "2";
    machine.add_receipt();
    machine.capture.windows->slot = machine.capture.identity.slot = "0000:02:00.0";
    std::snprintf(machine.capture.adapter.slot, sizeof(machine.capture.adapter.slot), "0000:02:00.0");
    std::snprintf(machine.capture.target.slot, sizeof(machine.capture.target.slot), "0000:02:00.0");
    machine.add_receipt();
    machine.apply(kPowerEdit);
}

TEST(writer_editor_refuses_an_override_saved_at_another_slot) {
    // The bus was renumbered: the other kind is still saved at the slot this GPU had before.
    Shared machine;
    machine.capture.windows->slot = machine.capture.identity.slot = "0000:02:00.0";
    std::snprintf(machine.capture.adapter.slot, sizeof(machine.capture.adapter.slot), "0000:02:00.0");
    std::snprintf(machine.capture.target.slot, sizeof(machine.capture.target.slot), "0000:02:00.0");
    // Under another driver key it could not be removed any more, and its records are not in this one.
    machine.capture.windows->driver_key = machine.target.driver_key;
    machine.capture.windows->driver_key.back() = '7';
    const auto left = machine.add_receipt();
    CHECK_EQ(machine.next_edit(), "accepted");
    machine.clear(left);
    machine.capture.windows->driver_key = machine.target.driver_key;
    machine.add_receipt();
    CHECK(contains(machine.next_edit(), kWeights));
}

TEST(writer_other_kind_refuses_while_this_editor_is_active) {
    Shared machine;
    const Json active = machine.apply(kPowerEdit);
    const std::string refused = refusal([&] { machine.add_receipt(); });
    CHECK(contains(refused, "an override of the BIOS fields and driver settings"));
    CHECK(druta::ui::active_weight_receipts(machine.store()).empty());
    CHECK_EQ(state_of(machine.run(active, true)), "restored");
    machine.add_receipt();
}

TEST(writer_last_written_goes_first) {
    Shared machine;
    const Original original(machine);
    const Json active = machine.apply(kPowerEdit);  // romOverride00
    auto weights = machine.add_weights("romOverride01");
    const Json both = machine.values;
    machine.quiet();
    Json result = machine.run(active, true);
    CHECK_EQ(result["ok"], false);
    CHECK(contains(result["message"], kWeights) && contains(result["message"], "Remove it first"));
    CHECK_EQ(result["message"], order_conflict(active, true, machine));
    CHECK(machine.untouched() && machine.values == both);
    CHECK_EQ(result["state"], "active");  // it still is
    CHECK(contains(writer_conflict(machine, machine.target), kWeights));
    CHECK(recovery_receipt(machine, kSlot) == result);

    machine.remove_weights("romOverride01", weights);
    CHECK_EQ(order_conflict(active, true, machine), "");
    CHECK_EQ(state_of(machine.run(recovery_receipt(machine, kSlot), true)), "restored");
    CHECK(original.in(machine, false) && machine.nothing_active());

    // Somebody else's later record is protected in the same way, without a name for it.
    const Json again = machine.apply(kPowerEdit);
    machine.values["romOverride01"] = machine.record();
    CHECK(contains(order_conflict(again, true, machine), "that Druta did not write"));
    machine.values.erase("romOverride01");
    CHECK_EQ(state_of(machine.run(again, true)), "restored");

    // The other way round this editor was last, and the weights stay in effect.
    weights = machine.add_weights("romOverride00");
    machine.clear(weights);  // an earlier version did not look for it
    const Json later = machine.apply(kPowerEdit);
    machine.add_weights("romOverride00");
    result = machine.run(later, true);
    CHECK_EQ(result["state"], "restored");
    CHECK(!contains(result["message"], kOtherImage));
    CHECK(machine.values.contains("romOverride00") && machine.running[machine.patched] != machine.bios[machine.patched]);
}

TEST(writer_later_records_stop_a_rollback_too) {
    Shared machine;
    const Json receipt = prepare(machine.card.gpu, kPowerEdit, machine);
    machine.quiet();
    machine.on_restart = [&] {
        machine.values["romOverride01"] = machine.record();
        machine.outcome = {false, false, "The restart was refused"};
    };
    const Json result = machine.run(receipt);
    CHECK_EQ(result["state"], "recovery-required");
    CHECK(contains(result["message"], "that Druta did not write"));
    CHECK_EQ(machine.count("write"), 1u);
    CHECK(machine.values.contains("romOverride00") && machine.values.contains("romOverride01"));
    machine.on_restart = [] {};
    machine.outcome = {true, false, "Restart completed"};
    machine.values.erase("romOverride01");
    CHECK_EQ(state_of(machine.run(recovery_receipt(machine, kSlot), true)), "restored");
}

// The weights were removed below this edit, so its record is behind a gap and its saved image never comes back.
TEST(writer_restore_ends_after_the_override_below_is_gone) {
    Shared machine;
    auto weights = machine.add_weights("romOverride00");
    machine.clear(weights);
    const Json active = machine.apply(kPowerEdit);
    CHECK(machine.values.contains("romOverride01"));
    machine.values.erase("romOverride00");
    machine.boot();
    CHECK_EQ(machine.maximum(), 450000);
    CHECK(contains(machine.next_edit(), "gap"));
    machine.quiet();
    const Json result = machine.run(active, true);
    CHECK_EQ(result["state"], "restored");
    CHECK_EQ(result["ok"], true);
    CHECK(contains(result["message"], kOtherImage));
    CHECK_EQ(machine.count("restart"), 1u);
    CHECK(machine.running == machine.bios && machine.nothing_active());
    CHECK(load_receipt(machine, path_of(result)) == result);
    CHECK_EQ(machine.next_edit(), "accepted");
}

// A clock session patches the image for one start and takes its records away again. The restart of
// another edit therefore loads an image without them, and so does its rollback.
TEST(writer_apply_over_a_volatile_image_ends_without_blocking) {
    Shared machine;
    const Json values = machine.values;
    machine.running[machine.patched] ^= 0x55;
    const Json receipt = prepare(machine.card.gpu, kPowerEdit, machine);
    machine.quiet();
    Json result = machine.run(receipt);
    CHECK_EQ(result["state"], "rolled-back");
    CHECK_EQ(result["ok"], false);
    CHECK(contains(result["message"], "did not load exactly the expected BIOS image") &&
          contains(result["message"], kOtherImage));
    CHECK_EQ(machine.count("restart"), 2u);
    CHECK(machine.values == values && machine.running == machine.bios && machine.nothing_active());
    machine.apply(kPowerEdit);
    CHECK_EQ(state_of(machine.run(recovery_receipt(machine, kSlot), true)), "restored");

    // The undo that an earlier version could never finish, here with voltage requests to send again.
    machine.request();
    machine.running[machine.patched] ^= 0x55;
    const Json ceiling = prepare(machine.card.gpu, kCeiling, machine);
    machine.outcome = {false, false, "The restart was refused"};
    CHECK_EQ(state_of(machine.run(ceiling)), "recovery-required");
    CHECK(machine.values == values);
    machine.outcome = {true, false, "Restart completed"};
    machine.quiet();
    result = machine.run(recovery_receipt(machine, kSlot), true);
    CHECK_EQ(result["state"], "restored");
    CHECK(contains(result["message"], kOtherImage) && contains(result["message"], "voltage requests were not sent again"));
    CHECK_EQ(machine.count("replay"), 0u);
    CHECK(machine.nothing_active());
    CHECK_EQ(machine.next_edit(), "accepted");
}

TEST(writer_restore_is_not_finished_while_the_edit_runs_or_the_registry_differs) {
    Shared machine;
    const Json active = machine.apply(kPowerEdit);
    // Windows reports a restart, but the edited image is still there.
    machine.loads = [edited = machine.running](Bytes) { return edited; };
    Json result = machine.run(active, true);
    CHECK_EQ(result["state"], "recovery-required");
    CHECK(!machine.nothing_active());

    // Another image, and somebody put a record into the registry again.
    machine.loads = [](Bytes image) {
        image.back() ^= 1;
        return image;
    };
    machine.on_restart = [&] { machine.values["romOverride00"] = machine.record(); };
    result = machine.run(recovery_receipt(machine, kSlot), true);
    CHECK_EQ(result["state"], "recovery-required");
    CHECK(!machine.nothing_active());
    machine.on_restart = [] {};
    machine.values.erase("romOverride00");
    CHECK_EQ(state_of(machine.run(recovery_receipt(machine, kSlot), true)), "restored");
    CHECK(machine.nothing_active());
}
