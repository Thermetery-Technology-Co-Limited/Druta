// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <drutacore/drutacore.h>
#include <array>
#include <optional>
#include <string>
#include <vector>
#include <functional>
#include "profile_io.h"
namespace druta::ui {
struct PowerIntegralApi {
    decltype(&dc_gpu_lock) lock=nullptr;
    decltype(&dc_gpu_unlock) unlock=nullptr;
    decltype(&dc_gpu_target_bind) target_bind=nullptr;
    decltype(&dc_gpu_identity_get) identity=nullptr;
    decltype(&dc_perf_probe_architecture) probe_architecture=nullptr;
    decltype(&dc_cl_abi) abi=nullptr;
    decltype(&dc_cl_rm) rm=nullptr;
    decltype(&dc_rm_transport_reset) transport_reset=nullptr;
    decltype(&dc_cl_policy_mask_set) policy_mask_set=nullptr;
    // Read-only STATUS decode for the explicit Read's PMU output and effective limit.
    decltype(&dc_power_arbitration_decode) decode=nullptr;
    decltype(&dc_cl_legacy_board_info) legacy_board_info=nullptr;
    decltype(&dc_cl_legacy_feedback_read) legacy_feedback=nullptr;
};
enum class PowerIntegralField { lower,upper };
struct PowerIntegralUndo {
    bool owned=false,confirmed=false,recovery=false,conflict=false;
    uint16_t initial=0,previous=0,requested=0;
    bool can_undo=false;
};
struct PowerIntegralRow {
    uint32_t policy=0,type=0,channel=0,unit=0,request=0;
    uint16_t lower=0,upper=0,reported_lower=0,reported_upper=0;
    uint8_t past_samples=0,next_samples=0;
    uint8_t default_past_samples=0,default_next_samples=0; // INFO's reported defaults
    // Python _report: the STATUS read inside an explicit Read (raw mW or mA). Unknown
    // when STATUS was not read, failed or reports the row unavailable.
    std::optional<uint32_t> pmu_output,effective;
    bool available=false;
    bool compact_defaults=false;
    std::string reason,binding;
    std::array<PowerIntegralUndo,2> undo{};
};
// PowerIntegralData::message after a successful read (Focused shows it as is;
// Classic shows Python's "Read complete." for it).
inline constexpr char power_integral_read_message[]="Current feedback requests read.";
struct PowerIntegralData {
    bool current=false;
    dc_gpu_identity identity{};
    std::optional<dc_target> target;
    std::vector<PowerIntegralRow> rows;
    std::string message;
    // The last failed read's message, cleared by a successful read. Classic shows
    // Python's "Feedback adjustment read failed: ..." while message still equals it.
    std::string read_error;
    bool profile_undo_available=false,profile_recovery_pending=false;
};
struct PowerIntegralResult {
    bool ok=false,may_have_changed=false,rollback_attempted=false,rollback_verified=false;
    std::string message;
};
struct PowerIntegralKey {uint32_t policy=0;PowerIntegralField field=PowerIntegralField::lower;};
struct PowerIntegralRequest {
    uint32_t policy=0;PowerIntegralField field=PowerIntegralField::lower;uint32_t raw=0;
    uint32_t type=0,channel=0,unit=0;
    std::optional<uint16_t> expected;
    std::string binding;
};
// Typed selected-field receipt. Immutable bytes below are comparison-only,
// never replayed through SET. A partial receipt contains only launched fields.
struct PowerIntegralPlan {
    bool ok=false;dc_gpu_identity identity{};dc_target target{};
    std::vector<PowerIntegralRequest> requests;
    std::vector<uint16_t> before;
    std::vector<PowerIntegralUndo> previous_owners;
    std::vector<std::string> bindings;
    std::string message;
    bool changes()const{for(size_t i=0;i<requests.size()&&i<before.size();++i)if(requests[i].raw!=before[i])return true;return false;}
};
ProfileJson capture_power_integral_profile(const PowerIntegralData&,const std::vector<PowerIntegralKey>&);
// Native or released schema-2 Python power_integral. Pure, stage-only.
std::vector<PowerIntegralRequest> stage_power_integral_profile(const ProfileJson&,const PowerIntegralData&,bool validate_ranges=true);
// Ratio is an unsigned U4.12 value, rounded half up, not a measured power limit.
std::optional<uint16_t> power_integral_percent_to_raw(double percent);
double power_integral_raw_to_percent(uint16_t raw);
// One worker-owned instance per open adapter. No destructor writes, persistence,
// opaque replay, automatic startup apply or implicit whole-table restoration.
class PowerIntegralService {
public:
    PowerIntegralService(PowerIntegralApi api,dc_gpu* gpu,const dc_gpu_identity& identity);
    void set_history_callback(std::function<void()> callback);
    // INFO and CONTROL only. History and profile captures, profile application and the
    // Focused Read use it, so it sends exactly what it always sent.
    PowerIntegralData read();
    // Classic's explicit Read only (Python PowerIntegralController._report): read() plus one
    // read-only STATUS GET for each row's PMU output and effective limit. A failed STATUS
    // read or decode is not fatal and leaves both unknown.
    PowerIntegralData read_with_status();
    PowerIntegralResult apply(uint32_t policy,PowerIntegralField field,uint32_t raw,std::optional<uint16_t> expected={});
    PowerIntegralResult restore(uint32_t policy,PowerIntegralField field);
    PowerIntegralResult undo(uint32_t policy,PowerIntegralField field);
    PowerIntegralPlan preview(const std::vector<PowerIntegralRequest>&);
    PowerIntegralResult verify(const PowerIntegralPlan&, bool original = false);
    PowerIntegralResult apply(const std::vector<PowerIntegralRequest>&,
        const std::function<void(const PowerIntegralPlan&)>& before_write={});
    PowerIntegralResult restore(const PowerIntegralPlan&);
    PowerIntegralResult undo_profile();
    PowerIntegralResult recover_profile();
    const PowerIntegralData& data() const {return data_;}
    bool has_undo() const;
private:
    struct Snapshot {dc_power_layout layout{};std::vector<uint32_t> info,control;std::optional<dc_legacy_board_info> legacy;};
    struct Owned {
        PowerIntegralUndo value;std::vector<uint32_t> info_row;bool pending=false;
        std::optional<uint16_t> pending_before,pending_after;
    };
    PowerIntegralApi api_;dc_gpu* gpu_;std::optional<dc_target> target_;
    std::function<void()> history_callback_;
    dc_gpu_identity identity_{};
    PowerIntegralData data_;
    std::array<std::array<Owned,2>,32> owned_{};
    std::optional<PowerIntegralPlan> profile_undo_;
    PowerIntegralPlan plan(const Snapshot&,const std::vector<PowerIntegralRequest>&);
    PowerIntegralResult restore_profile_locked(const PowerIntegralPlan&);
    bool binding();
    PowerIntegralData read(bool status);
    bool capture(Snapshot& state,bool read_only=false);
    bool capture_once(Snapshot& state,int32_t& kind,bool read_only);
    void publish(const Snapshot& state);
    bool dispatch(const Snapshot& state,uint32_t policy,PowerIntegralField field,uint16_t raw,Snapshot& after,
        const std::function<void()>& on_launch={});
    PowerIntegralResult restore_locked(uint32_t policy,PowerIntegralField field,bool previous);
    PowerIntegralResult report(PowerIntegralResult);
};
}
