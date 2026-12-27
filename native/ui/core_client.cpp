/* Druta - Copyright (C) 2026 Thermetery Technology Co Limited
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "core_client.h"
#include "pascal_clock_table.h"
#include "fan_profile.h"
#include "icx_preset.h"
#include "profile_io.h"
#include "voltage_offsets_profile.h"
#include "voltage_offsets_capture.h"
#include "curve_profile.h"
#include "scoped_profile.h"
#include "profile_catalog.h"
#include "expert_request.h"
#include "expert_plan.h"
#include "controller_profile_order.h"
#include "python_scoped_profile.h"
#include "python_full_profile.h"
#include "policy_annotation_profile.h"
#include "clock_monitor_service.h"
#include "clock_effect_verify.h"
#include "vbios_override_inventory.h"
#include "model_input_inventory.h"
#include "timing_model.h"
#include "timing_profile.h"
#include "timing_capture.h"
#include "timing_cuda_process.h"
#include <thread>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <sstream>
#include <locale>
#include <set>
#include <chrono>
#include <ctime>
#include <stdexcept>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace druta::ui {
namespace {
size_t index(ControlId id) { return static_cast<size_t>(id); }

struct BoardPowerBounds {
    int64_t low_mw, high_mw;
    bool xoc;

    bool contains(int64_t mw) const { return low_mw <= mw && mw <= high_mw; }

    std::string description() const {
        std::ostringstream text;
        text.imbue(std::locale::classic());
        text.precision(12);
        text << low_mw / 1000.0 << " to " << high_mw / 1000.0 << " W";
        return text.str();
    }
};

std::optional<uint32_t> board_power_mw(double watts) {
    const double mw = std::round(watts * 1000.0);
    // Round the intermediate product and check the round trip. Even an exact
    // mW value such as 128.002 W can multiply to a slightly non-integral double.
    if (!std::isfinite(mw) || mw <= 0 || mw >= UINT32_MAX || mw / 1000.0 != watts) return std::nullopt;
    return static_cast<uint32_t>(mw);
}

template<class F, class... A> dc_status retry(F f, A... args) {
    if (!f) return DC_E_UNRECOGNIZED;
    dc_status s = f(args...);
    return s == DC_OK ? s : f(args...);
}
bool same_identity(const dc_gpu_identity& a, const dc_gpu_identity& b) {
    return a.slot[0] && b.slot[0] && (b.nvapi_ok || b.nvml_ok) && std::strcmp(a.slot, b.slot) == 0 &&
        std::strcmp(a.uuid, b.uuid) == 0 && a.nvapi_selected == b.nvapi_selected &&
        a.nvml_selected == b.nvml_selected && a.nvapi_handle == b.nvapi_handle &&
        a.nvapi_devid == b.nvapi_devid && a.nvapi_subsys == b.nvapi_subsys &&
        a.nvml_has_devid == b.nvml_has_devid && a.nvml_devid == b.nvml_devid &&
        a.nvml_subsys == b.nvml_subsys && !a.pairing_error[0] && !b.pairing_error[0];
}
class Client final : public IBackend {
    CoreApi api_{};
    dc_gpu* gpu_ = nullptr;
    dc_gpu_identity opened_{};
    LiveData last_{};
    struct HistoryFailure : std::runtime_error {using std::runtime_error::runtime_error;};
    // There is no known request a snapshot could hold: the driver never reports an earlier
    // adaptive power request, and an uncertain one has no value. That must not stop the write.
    struct NoEarlierRequest : std::runtime_error {using std::runtime_error::runtime_error;};
    static ProfileJson earlier_power_saving(const PowerSavingData& data,const std::vector<PowerSavingKey>& keys){
        for(const auto& row:data.rows)if(row.key.family==PowerSavingFamily::adaptive&&row.availability==VoltagePolicyAvailability::available&&!row.stale&&(row.uncertain||!row.value)&&std::find(keys.begin(),keys.end(),row.key)!=keys.end())
            throw NoEarlierRequest("the driver does not report an earlier adaptive power request");
        return capture_power_saving_profile(data,keys);
    }
    struct HistoryGroup {std::string action;std::function<ProfileJson()> capture;bool required=true,attempted=false;};
    std::shared_ptr<HistoryGroup> history_group_;
    unsigned history_depth_=0;bool history_suppressed_=false,history_attempted_=false,history_timing_pinned_=false;Command::Operation history_operation_=Command::Operation::apply;std::string history_warning_,history_backup_notice_,timing_backup_token_,timing_backup_path_;std::shared_ptr<const PolicyAnnotations> history_annotations_;
    struct HistoryScope {
        Client& client;std::shared_ptr<HistoryGroup> previous;
        HistoryScope(Client& c,std::string action,std::function<ProfileJson()> capture,bool required):client(c),previous(c.history_group_){if(!previous)c.history_group_=std::make_shared<HistoryGroup>(HistoryGroup{std::move(action),std::move(capture),required,false});}
        ~HistoryScope(){client.history_group_=previous;}
    };
    void before_history(const std::string& action,const std::function<ProfileJson()>& capture,bool required=true){
        if(history_suppressed_||!api_.history||!api_.history->save)return;
        std::string selected_action=action;auto selected_capture=capture;
        if(!history_group_){if(history_attempted_)return;history_attempted_=true;}
        if(history_group_){if(history_group_->attempted)return;history_group_->attempted=true;selected_action=history_group_->action;selected_capture=history_group_->capture;required=history_group_->required;}
        // Saved profiles belong to a UUID. A card without one can have no snapshot, but keeps its controls.
        if(!opened_.uuid[0])required=false;
        try{const auto document=selected_capture();const bool incomplete=document.contains("incomplete")&&!document["incomplete"].empty();if(required&&incomplete)throw std::runtime_error("Selected reverse capture is incomplete");api_.history->save(selected_action,document);if(incomplete)history_warning_="Disk Undo snapshot is incomplete; this write is unprotected for the missing fields";}
        catch(const NoEarlierRequest& e){history_warning_=std::string("No disk Undo snapshot: ")+e.what();}
        catch(const std::exception& e){if(required)throw HistoryFailure(std::string("Could not save disk Undo; nothing written: ")+e.what());history_warning_=std::string("Could not save complete disk Undo; write continuing unprotected: ")+e.what();}
    }
    struct TimingHistoryScope {Client& client;bool prior;explicit TimingHistoryScope(Client& c):client(c),prior(c.history_timing_pinned_){c.history_timing_pinned_=true;}~TimingHistoryScope(){client.history_timing_pinned_=prior;}};
    void ensure_timing_backup(bool pinned){
        if(history_suppressed_||!api_.history)return;
        try{
            if(!timings_||!timing_transport_)throw std::runtime_error("Timing helper unavailable");
            if(!pinned){std::string why;if(!timing_transport_->pin(why))throw std::runtime_error(why);struct Unpin{TimingTransport& transport;~Unpin(){transport.unpin();}}unpin{*timing_transport_};ensure_timing_backup(true);return;}
            const auto token=timing_transport_->token();if(!timing_backup_token_.empty()&&timing_backup_token_==token)return;
            if(!api_.history->backup)throw std::runtime_error("Required captured timing backup storage unavailable");
            const auto current=pinned?timings_->capture_pinned():timings_->capture();if(!current.ok)throw std::runtime_error(current.message);
            const auto id=history_identity();const auto document=capture_timing_editor_profile(id,current,{});const auto path=api_.history->backup(document);
            if(path.empty()||path.size()>32768||path.find('\0')!=std::string::npos)throw std::runtime_error("Captured timing backup returned no usable path");
            timing_backup_token_=current.helper_token;timing_backup_path_=path;history_backup_notice_="Captured timing backup: "+path;
        }catch(const std::exception& e){throw HistoryFailure(std::string("Required captured timing backup failed; no timing write issued: ")+e.what());}
    }
    void before_full_history(const std::string& action){before_history(action,[this]{Command request;request.annotation_snapshot=history_annotations_;return capture_full_document(request);},false);}
    std::unique_ptr<PerfViewService> perf_;
    std::unique_ptr<PowerArbitrationService> arbitration_;
    std::unique_ptr<PowerWeightsService> power_weights_;
    std::vector<uint8_t> displayed_clock_image_;
    std::unique_ptr<PowerIntegralService> power_integral_;
    std::unique_ptr<VoltagePolicyService> voltage_policy_;
    std::unique_ptr<VoltageTablesService> voltage_tables_;
    std::unique_ptr<VoltageLimitsService> voltage_limits_;
    std::unique_ptr<PowerSavingService> power_saving_;
    std::unique_ptr<ClockGatingService> clock_gating_;
    struct HistoryCallbackScope {std::function<void()> clear;~HistoryCallbackScope(){clear();}};
    ProfileJson history_voltage_tables(const std::vector<VoltageTableKey>& keys){const auto& current=voltage_tables_->read();std::vector<VoltageTableKey> requests,offsets;for(auto key:keys)(key.family==VoltageTableFamily::offsets?offsets:requests).push_back(key);std::vector<ProfileComponent> documents;if(!requests.empty())documents.push_back({"Voltage requests",capture_voltage_tables_profile(current,requests)});if(!offsets.empty())documents.push_back({"Installed offsets",capture_voltage_offsets_profile(current,offsets)});if(documents.empty())throw std::runtime_error("Choose voltage fields for disk Undo");return documents.size()==1?documents.front().document:compose_profiles(documents);}
    ActionResult power_saving_action(const Command& cmd) {
        ActionResult out;if(!power_saving_){out.message="Power saving controls unavailable";return out;}
        HistoryCallbackScope history{[this]{power_saving_->set_history_callback({});}};power_saving_->set_history_callback([this,&cmd]{before_history("power-saving",[this,&cmd]{std::vector<PowerSavingKey> keys;if(cmd.power_saving_requests&&!cmd.power_saving_requests->empty())for(const auto& r:*cmd.power_saving_requests)keys.push_back(r.key);else if(cmd.power_saving_selection)keys=*cmd.power_saving_selection;return earlier_power_saving(power_saving_->read(),keys);},!(cmd.saving_lifecycle_release&&cmd.operation==Command::Operation::power_saving_apply&&cmd.power_saving_requests&&cmd.power_saving_requests->size()==1&&cmd.power_saving_requests->front().value==0&&(cmd.power_saving_requests->front().key.family==PowerSavingFamily::gr_elpg||cmd.power_saving_requests->front().key.family==PowerSavingFamily::individual||cmd.power_saving_requests->front().key.family==PowerSavingFamily::difr)));});
        try {
            if(cmd.operation==Command::Operation::power_saving_read){
                const auto& data=power_saving_->read(cmd.saving_families);out.message=data.message;
                out.ok=std::any_of(data.rows.begin(),data.rows.end(),[&](const auto& row){return (cmd.saving_families&(1u<<static_cast<unsigned>(row.key.family))) && row.availability==VoltagePolicyAvailability::available && !row.stale;});
            }else if(cmd.operation==Command::Operation::power_saving_save){
                if(!cmd.power_saving_selection||cmd.profile_path.empty())throw std::runtime_error("Choose power saving fields and profile path");
                write_profile(cmd.profile_path,capture_power_saving_profile(power_saving_->read(),*cmd.power_saving_selection));out.ok=true;out.message="Selected power saving requests saved";
            }else{
                PowerSavingResult result;
                if(cmd.operation==Command::Operation::power_saving_apply && cmd.power_saving_requests && cmd.power_saving_requests->size()==1)result=power_saving_->apply(cmd.power_saving_requests->front());
                else if(cmd.operation==Command::Operation::power_saving_restore && cmd.power_saving_selection && cmd.power_saving_selection->size()==1)result=power_saving_->restore_initial(cmd.power_saving_selection->front());
                else if(cmd.operation==Command::Operation::power_saving_undo)result=power_saving_->undo();
                else if(cmd.operation==Command::Operation::power_saving_recover)result=power_saving_->recover();
                else if(cmd.operation==Command::Operation::power_saving_release)result=power_saving_->release_owned();
                else throw std::runtime_error("Choose one power saving request to apply");
                out.ok=result.ok;out.may_have_changed=result.may_have_changed;out.message=result.message;
            }
        }catch(const std::exception& error){out.message=error.what();}
        last_.power_saving=std::make_shared<PowerSavingData>(power_saving_->state());return out;
    }
    ActionResult clock_gating_action(const Command& cmd) {
        ActionResult out;if(!clock_gating_){out.message="Clock gating controls unavailable";return out;}
        HistoryCallbackScope history{[this]{clock_gating_->set_history_callback({});}};clock_gating_->set_history_callback([this,&cmd]{before_history("clock-gating",[this,&cmd]{std::vector<ClockGatingFamily> keys;if(cmd.clock_gating_requests&&!cmd.clock_gating_requests->empty())for(const auto& r:*cmd.clock_gating_requests)keys.push_back(r.family);else if(cmd.clock_gating_selection)keys=*cmd.clock_gating_selection;return capture_clock_gating_profile(clock_gating_->read(),keys);});});
        try {
            if(cmd.operation==Command::Operation::clock_gating_read){
                const auto& data=clock_gating_->read(cmd.clock_families);out.message=data.message;
                for(size_t i=0;i<data.families.size();++i)if((cmd.clock_families&(1u<<i))&&data.families[i].availability==VoltagePolicyAvailability::available&&!data.families[i].stale)out.ok=true;
            }else if(cmd.operation==Command::Operation::clock_gating_save){
                if(!cmd.clock_gating_selection||cmd.profile_path.empty())throw std::runtime_error("Choose clock gating fields and profile path");
                write_profile(cmd.profile_path,capture_clock_gating_profile(clock_gating_->read(),*cmd.clock_gating_selection));out.ok=true;out.message="Selected clock gating requests saved";
            }else{
                ClockGatingResult result;
                if(cmd.operation==Command::Operation::clock_gating_apply && cmd.clock_gating_requests)result=clock_gating_->apply(*cmd.clock_gating_requests);
                else if(cmd.operation==Command::Operation::clock_gating_undo)result=clock_gating_->undo();
                else if(cmd.clock_gating_selection && cmd.clock_gating_selection->size()==1){
                    const auto family=cmd.clock_gating_selection->front();
                    if(cmd.operation==Command::Operation::clock_gating_release)result=clock_gating_->release(family);
                    else if(cmd.operation==Command::Operation::clock_gating_restore)result=clock_gating_->restore_initial(family);
                    else if(cmd.operation==Command::Operation::clock_gating_recover)result=clock_gating_->recover(family);
                    else throw std::runtime_error("Invalid clock gating operation");
                }else throw std::runtime_error("Choose a clock gating family");
                out.ok=result.ok;out.may_have_changed=result.may_have_changed;out.message=result.message;
            }
        }catch(const std::exception& error){out.message=error.what();}
        if(cmd.operation!=Command::Operation::clock_gating_read&&cmd.operation!=Command::Operation::clock_gating_save)clock_gating_->publish_result(out.message);
        last_.clock_gating=std::make_shared<ClockGatingData>(clock_gating_->state());return out;
    }
    ActionResult voltage_tables_action(const Command& cmd) {
        ActionResult out;
        if (!voltage_tables_) { out.message="Voltage request tables unavailable"; return out; }
        HistoryCallbackScope history{[this]{voltage_tables_->set_history_callback({});}};voltage_tables_->set_history_callback([this,&cmd]{before_history("voltage-requests",[this,&cmd]{std::vector<VoltageTableKey> keys;if(cmd.voltage_table_requests&&!cmd.voltage_table_requests->empty())for(const auto& r:*cmd.voltage_table_requests)keys.push_back(r.key);else if(cmd.voltage_table_selection)keys=*cmd.voltage_table_selection;return history_voltage_tables(keys);});});
        try {
            if (cmd.operation==Command::Operation::voltage_tables_read) {
                const auto& data=voltage_tables_->read(cmd.voltage_families);
                out.ok=cmd.voltage_families!=0 && !(cmd.voltage_families&~3u)
                    && (!(cmd.voltage_families&1)||data.requests_complete)
                    && (!(cmd.voltage_families&2)||data.offsets_recognized);
                out.message=data.message;
            } else if (cmd.operation==Command::Operation::voltage_tables_save) {
                if (!cmd.voltage_table_selection || cmd.profile_path.empty()) throw std::runtime_error("Choose voltage fields and a profile path");
                const auto& fresh=voltage_tables_->read(cmd.voltage_families);
                write_profile(cmd.profile_path,cmd.voltage_families==2?capture_voltage_offsets_profile(fresh,*cmd.voltage_table_selection):capture_voltage_tables_profile(fresh,*cmd.voltage_table_selection));
                out.ok=true; out.message="Selected voltage requests saved; no settings applied";
            } else {
                VoltageTablesResult result;
                if (cmd.operation==Command::Operation::voltage_tables_apply && cmd.voltage_table_requests) result=voltage_tables_->apply(*cmd.voltage_table_requests);
                else if (cmd.operation==Command::Operation::voltage_tables_restore && cmd.voltage_table_selection && cmd.voltage_table_selection->size()==1) result=voltage_tables_->restore_initial(cmd.voltage_table_selection->front());
                // Older callers use the default read mask (3); their Undo
                // still belongs to requests. Offsets require explicit family 2.
                else if (cmd.operation==Command::Operation::voltage_tables_undo) result=voltage_tables_->undo(cmd.voltage_families==3?1:cmd.voltage_families);
                else if (cmd.operation==Command::Operation::voltage_tables_recover) result=voltage_tables_->recover(cmd.voltage_families==3?1:cmd.voltage_families);
                else throw std::runtime_error("Missing or invalid voltage request table operation");
                out.ok=result.ok; out.may_have_changed=result.may_have_changed; out.message=result.message;
            }
        } catch (const std::exception& error) { out.message=error.what(); }
        if(cmd.operation!=Command::Operation::voltage_tables_read&&cmd.operation!=Command::Operation::voltage_tables_save)voltage_tables_->publish_result(out.message);
        last_.voltage_tables=std::make_shared<VoltageTablesData>(voltage_tables_->state());
        return out;
    }
    ActionResult voltage_limits_action(const Command& cmd) {
        ActionResult out;
        if (!voltage_limits_) { out.message="Voltage definitions unavailable"; return out; }
        HistoryCallbackScope history{[this]{voltage_limits_->set_history_callback({});}};voltage_limits_->set_history_callback([this,&cmd]{before_history("voltage-limits",[this,&cmd]{std::vector<VoltageLimitKey> keys;if(cmd.voltage_limit_requests&&!cmd.voltage_limit_requests->empty())for(const auto& r:*cmd.voltage_limit_requests)keys.push_back(r.key);else if(cmd.voltage_limit_selection)keys=*cmd.voltage_limit_selection;return capture_voltage_limits_profile(voltage_limits_->read(),keys);});});
        try {
            if (cmd.operation==Command::Operation::voltage_limits_read) {
                const auto& data=voltage_limits_->read(cmd.voltage_families);
                out.ok=std::any_of(data.rows.begin(),data.rows.end(),[](const auto& row){return row.availability==VoltagePolicyAvailability::available && !row.stale;});
                out.message=data.message;
            } else if (cmd.operation==Command::Operation::voltage_limits_save) {
                if (!cmd.voltage_limit_selection || cmd.profile_path.empty()) throw std::runtime_error("Choose voltage definitions and a profile path");
                const auto& fresh=voltage_limits_->read();
                write_profile(cmd.profile_path,capture_voltage_limits_profile(fresh,*cmd.voltage_limit_selection));
                out.ok=true; out.message="Selected voltage definitions saved; no settings applied";
            } else {
                VoltageLimitsResult result;
                if (cmd.operation==Command::Operation::voltage_limits_apply && cmd.voltage_limit_requests) result=voltage_limits_->apply(*cmd.voltage_limit_requests);
                else if ((cmd.operation==Command::Operation::voltage_limits_restore || cmd.operation==Command::Operation::voltage_limits_rom) && cmd.voltage_limit_selection && cmd.voltage_limit_selection->size()==1)
                    result=cmd.operation==Command::Operation::voltage_limits_restore ? voltage_limits_->restore_initial(cmd.voltage_limit_selection->front()) : voltage_limits_->restore_rom(cmd.voltage_limit_selection->front());
                else if (cmd.operation==Command::Operation::voltage_limits_undo) result=voltage_limits_->undo();
                else if (cmd.operation==Command::Operation::voltage_limits_recover) result=voltage_limits_->recover();
                else throw std::runtime_error("Missing or invalid voltage definition operation");
                out.ok=result.ok; out.may_have_changed=result.may_have_changed; out.message=result.message;
            }
        } catch (const std::exception& error) { out.message=error.what(); }
        if(cmd.operation!=Command::Operation::voltage_limits_read&&cmd.operation!=Command::Operation::voltage_limits_save)voltage_limits_->publish_result(out.message);
        last_.voltage_limits=std::make_shared<VoltageLimitsData>(voltage_limits_->state());
        return out;
    }
    ActionResult voltage_policy_action(const Command& cmd) {
        ActionResult result;
        if (!voltage_policy_) { result.message = "Voltage policy controls unavailable"; return result; }
        HistoryCallbackScope history{[this]{voltage_policy_->set_history_callback({});}};voltage_policy_->set_history_callback([this,&cmd]{before_history("voltage-policy",[this,&cmd]{if(!cmd.voltage_policy)throw std::runtime_error("Choose voltage policy fields");return capture_voltage_policy_profile(voltage_policy_->read(cmd.voltage_policy->selection),cmd.voltage_policy->selection);});});
        if (cmd.operation == Command::Operation::voltage_policy_read) {
            const auto selection = cmd.voltage_policy ? cmd.voltage_policy->selection : voltage_all_policies;
            last_.voltage_policies = std::make_shared<VoltagePolicyData>(voltage_policy_->read(selection));
            result.ok = selection && !(selection & ~voltage_all_policies);
            for (size_t i = 0; i < last_.voltage_policies->rows.size(); ++i)
                if ((selection & (1u << i)) && last_.voltage_policies->rows[i].availability != VoltagePolicyAvailability::available) result.ok = false;
            result.message = last_.voltage_policies->message;
            return result;
        }
        if(cmd.operation==Command::Operation::voltage_policy_save){
            try{if(!cmd.voltage_policy||cmd.profile_path.empty())throw std::runtime_error("Choose selected policy fields and a file");
                const auto& fresh=voltage_policy_->read(cmd.voltage_policy->selection);
                write_profile(cmd.profile_path,capture_voltage_policy_profile(fresh,cmd.voltage_policy->selection));result.ok=true;result.message="Selected voltage policy requests saved";
            }catch(const std::exception& e){result.message=e.what();}
            last_.voltage_policies=std::make_shared<VoltagePolicyData>(voltage_policy_->state());return result;
        }
        VoltagePolicyResult applied;
        if (cmd.operation == Command::Operation::voltage_policy_apply && cmd.voltage_policy) applied = voltage_policy_->apply(*cmd.voltage_policy);
        else if (cmd.operation == Command::Operation::voltage_policy_restore && cmd.voltage_policy) applied = voltage_policy_->restore_initial(cmd.voltage_policy->selection);
        else if (cmd.operation == Command::Operation::voltage_policy_undo) applied = voltage_policy_->undo();
        else if (cmd.operation == Command::Operation::voltage_policy_recover) applied = voltage_policy_->recover();
        else { result.message = "Missing or unknown voltage policy request"; return result; }
        voltage_policy_->publish_result(applied.message);
        last_.voltage_policies = std::make_shared<VoltagePolicyData>(voltage_policy_->state());
        result.ok = applied.ok; result.may_have_changed = applied.may_have_changed; result.message = applied.message;
        return result;
    }
    ActionResult power_integral_action(const Command& cmd) {
        ActionResult result;
        if (!power_integral_) { result.message = "Power feedback controls unavailable"; return result; }
        HistoryCallbackScope history{[this]{power_integral_->set_history_callback({});}};power_integral_->set_history_callback([this,&cmd]{before_history("power-feedback",[this,&cmd]{std::vector<PowerIntegralKey> keys;if(cmd.integral_requests)for(const auto& r:*cmd.integral_requests)keys.push_back({r.policy,r.field});else if(cmd.integral_selection)keys=*cmd.integral_selection;else keys.push_back({cmd.integral_policy,cmd.integral_upper?PowerIntegralField::upper:PowerIntegralField::lower});const auto& current=power_integral_->read();
            for(const auto& row:current.rows)for(const auto& key:keys)if(cmd.operation==Command::Operation::power_integral_restore&&row.policy==key.policy&&row.undo[key.field==PowerIntegralField::upper].recovery)throw NoEarlierRequest("the outcome of the last request is unknown");
            return capture_power_integral_profile(current,keys);});});
        if (cmd.operation == Command::Operation::power_integral_read) {
            // Classic's explicit Read only adds the one read-only STATUS GET (PMU
            // output, effective limit); captures and apply paths keep read().
            last_.power_integral = std::make_shared<PowerIntegralData>(live_readouts_ ? power_integral_->read_with_status() : power_integral_->read());
            result.ok = last_.power_integral->current; result.message = last_.power_integral->message;
            return result;
        }
        if(cmd.operation>=Command::Operation::power_integral_save && cmd.operation<=Command::Operation::power_integral_recover_profile){
            try{PowerIntegralResult action;
                if(cmd.operation==Command::Operation::power_integral_save){
                    if(!cmd.integral_selection||cmd.profile_path.empty())throw std::runtime_error("Choose feedback fields and a file");
                    write_profile(cmd.profile_path,capture_power_integral_profile(power_integral_->read(),*cmd.integral_selection));action.ok=true;action.message="Selected feedback ratios saved";
                }else if(cmd.operation==Command::Operation::power_integral_undo_profile)action=power_integral_->undo_profile();
                else if(cmd.operation==Command::Operation::power_integral_recover_profile)action=power_integral_->recover_profile();
                else if(!cmd.integral_requests)throw std::runtime_error("No selected feedback requests");
                else if(cmd.operation==Command::Operation::power_integral_preview_profile){const auto plan=power_integral_->preview(*cmd.integral_requests);action.ok=plan.ok;action.message=plan.message;}
                else action=power_integral_->apply(*cmd.integral_requests);
                result.ok=action.ok;result.may_have_changed=action.may_have_changed;result.message=action.message;
            }catch(const std::exception& e){result.message=e.what();}
            last_.power_integral=std::make_shared<PowerIntegralData>(power_integral_->data());return result;
        }
        const auto field = cmd.integral_upper ? PowerIntegralField::upper : PowerIntegralField::lower;
        PowerIntegralResult applied;
        if (cmd.operation == Command::Operation::power_integral_apply) {
            std::optional<uint16_t> expected;
            if (cmd.expected_request_raw) {
                if (*cmd.expected_request_raw < 0 || *cmd.expected_request_raw > UINT16_MAX) {
                    result.message = "Invalid power feedback comparison value"; return result;
                }
                expected = static_cast<uint16_t>(*cmd.expected_request_raw);
            }
            applied = power_integral_->apply(cmd.integral_policy, field, cmd.integral_raw, expected);
        } else if (cmd.operation == Command::Operation::power_integral_undo) {
            applied = power_integral_->undo(cmd.integral_policy, field);
        } else if (cmd.operation == Command::Operation::power_integral_restore) {
            applied = power_integral_->restore(cmd.integral_policy, field);
        } else { result.message = "Unknown power feedback action"; return result; }
        last_.power_integral = std::make_shared<PowerIntegralData>(power_integral_->data());
        result.ok = applied.ok; result.may_have_changed = applied.may_have_changed; result.message = applied.message;
        return result;
    }
    std::unique_ptr<FrequencyLock> frequency_;
    ClockMonitorService clock_monitor_;
    struct OffsetCheck {
        std::string binding, message;
        bool verified = false;
        std::string observed;
        std::optional<uint32_t> private_domain;
        bool test_attempted = false;
    };
    std::map<uint32_t, OffsetCheck> offset_checks_;
    ClockEffectPending clock_test_pending_;
    struct ClockTestHold { uint32_t domain; bool legacy; };
    std::optional<ClockTestHold> clock_test_hold_;
    std::optional<uint32_t> clock_test_recovery_domain() const {
        if (clock_test_pending_.active) return clock_test_pending_.domain;
        if (clock_test_hold_) return clock_test_hold_->domain;
        return {};
    }
    std::function<bool()> clock_checks_cancelled_;
    std::string clock_driver_, clock_vbios_;
    std::optional<uint32_t> verified_xoc_request_mw_;
    bool nominal_board_only_ = false;
    std::string power_capture_error_;
    std::optional<std::chrono::steady_clock::time_point> power_capture_retry_at_;
    void clear_power_capture_error() {
        power_capture_error_.clear();
        power_capture_retry_at_.reset();
    }
    void set_power_capture_error(const std::string& reason, bool retry_later) {
        power_capture_error_ = reason;
        power_capture_retry_at_.reset();
        if (retry_later) power_capture_retry_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    }
    void refresh_original_board_power_range(const std::vector<dc_policy_row>& rows) {
        last_.original_board_power_range.reset();
        if (!api_.board_metadata || rows.empty()) return;
        try {
            auto live = std::make_unique<dc_cpc_metadata>();
            live->size = sizeof(*live);
            dc_error error{}; error.size = sizeof(error);
            if (api_.board_metadata(gpu_,live.get(),&error)!=DC_OK || live->schema!=1 || live->stable_reads!=2 ||
                live->semantic_role!=1 || live->client!=0xfe || std::strncmp(live->units,"mW",sizeof(live->units)) ||
                std::strncmp(live->slot,opened_.slot,sizeof(live->slot)) || live->device_id!=opened_.nvapi_devid ||
                live->subsystem_id!=opened_.nvapi_subsys || live->minimum_mw>live->rated_mw || live->rated_mw>live->maximum_mw) return;
            const auto row=std::find_if(rows.begin(),rows.end(),[&](const auto& r){return r.policy==live->native_index;});
            if(row==rows.end() || !row->board || row->unit!=0 || row->minimum!=live->minimum_mw ||
               row->default_value!=live->rated_mw || row->maximum!=live->maximum_mw) return;
            PowerWeightCaptureApi source;
            source.evidence=api_.voltage_evidence;
            source.clock_bind=api_.clock_bind;
            const auto capture=capture_firmware_image(std::move(source),opened_,gpu_,true);
            if(capture.identity.architecture!=live->architecture) return;
            const auto current=inspect_power_weight_image(capture.image,live->device_id);
            if(!current.ok || live->native_index>=current.policies.size()) return;
            const auto& firmware_row=current.policies[live->native_index];
            const auto& policy=firmware_row.metadata;
            if(!policy || policy->policy!=row->policy || policy->type!=row->type || policy->unit!=0 ||
               policy->channel!=row->channel || policy->minimum!=live->minimum_mw ||
               policy->default_value!=live->rated_mw || policy->maximum!=live->maximum_mw) return;
            const auto saved=original_power_range_image(capture);
            const auto original=saved==capture.image ? current : inspect_power_weight_image(saved,live->device_id);
            if(!original.ok || original.table_version!=current.table_version || original.header_size!=current.header_size ||
               original.stride!=current.stride || live->native_index>=original.policies.size()) return;
            const auto& prior_row=original.policies[live->native_index];
            const auto& prior=prior_row.metadata;
            if(prior_row.bios_type!=firmware_row.bios_type || !prior || prior->policy!=policy->policy ||
               prior->type!=policy->type || prior->channel!=policy->channel || prior->unit!=0 ||
               prior->minimum>prior->default_value || prior->default_value>prior->maximum) return;
            dc_gpu_identity after{};
            if(identity(after) && !std::strcmp(after.driver,capture.adapter.driver) && !std::strcmp(after.vbios,capture.adapter.vbios))
                last_.original_board_power_range=OriginalBoardPowerRange{prior->minimum,prior->maximum};
        } catch(const std::exception&) {
            // Optional evidence failure must preserve the ordinary power control.
        }
    }
    void clear_tuning_inspection() {
        last_.firmware_inventory.reset();
        last_.model_inputs.reset();
        last_.inspected_xoc_max_w.reset();
        last_.inspected_xoc_note.clear();
    }
    void invalidate_discovery() {
        last_.original_board_power_range.reset();
        nominal_board_only_ = false;
        clear_power_capture_error();
        clear_tuning_inspection();
        verified_xoc_request_mw_.reset();
        offset_checks_.clear();
        for (auto& row : last_.advanced_controls) {
            if (row.id.kind != AdvancedKind::clock_domain || row.clock_check == ClockCheck::recovery) continue;
            row.clock_check = ClockCheck::candidate;
            row.observed_clocks.clear();
            row.known_clocks.clear();
            row.observed_private_domain.reset();
            row.can_verify = row.state.writable = row.state.stock_writable = false;
            row.state.detail = "Clock capabilities changed. Refresh and verify this offset at P0.";
        }
    }
    ClockEffectApi clock_test_api() const {
        return {api_.identity, api_.telemetry, api_.clock_classify, api_.public_clocks,
                api_.clock_measurements, api_.clkdom_requests, api_.clkdom_layout,
                api_.clkdom_write_capability, api_.clkdom_set, api_.lock, api_.unlock, api_.clock_test_wait,
                api_.i2c.architecture};
    }
    std::optional<uint32_t> clock_architecture_;
    bool clock_architecture_attempted_ = false, clock_step_measured_ = false, hold_architecture_attempted_ = false;
    uint32_t clock_step_khz_ = 0;
    uint64_t clock_sample_ = 0;
    void clock_tick(const dc_telemetry* telemetry) {
        ClockMonitorInput input;
        input.telemetry = telemetry; input.sample_id = ++clock_sample_;
        input.now_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        input.architecture = clock_architecture_; input.step_khz = clock_step_khz_;
        input.step_measured = clock_step_measured_;
        last_.clock_monitor = std::make_shared<ClockMonitorData>(clock_monitor_.update(api_.clock_classify, input));
    }
    // Python refresh_control: each per-domain knob reads the paired private
    // domain from the rows the Monitor table already classified (no second
    // driver read). A failed or stale classification keeps the last pairing.
    void clock_domain_pairing() {
        last_.clock_domain_requests_only = api_.clkdom_blackwell && api_.clkdom_blackwell(gpu_) != 0;
        const auto& monitor = last_.clock_monitor;
        if (!api_.clkdom_pairing || !monitor || !monitor->available || monitor->stale) return;
        std::vector<uint32_t> live;
        for (const auto& row : monitor->rows)
            if (row.raw.has_prog_mhz && std::isfinite(row.raw.prog_mhz) && row.raw.prog_mhz != 0) live.push_back(row.raw.domain);
        dc_clkdom_pair pairs[DC_CLKDOM_SLOTS]{}; size_t count = 0;
        if (api_.clkdom_pairing(gpu_, 1, live.data(), live.size(), pairs, static_cast<size_t>(DC_CLKDOM_SLOTS), &count) == DC_OK && count <= DC_CLKDOM_SLOTS)
            last_.clock_domain_pairs.assign(pairs, pairs + count);
    }
    struct PowerSnapshot { uint32_t board = 0; std::vector<dc_policy_row> rows; std::vector<uint32_t> pin_ids; std::vector<int64_t> pin_values; std::optional<uint32_t> selected_policy; std::vector<uint32_t> selected_policies; bool guard_unselected_pins = false; std::optional<BoardPowerBounds> nominal_only; };
    // Integral receipts include the full adapter identity. Keep them immutable
    // on the heap so unrelated, recursively grouped Undo paths do not pay that
    // stack cost for every local record.
    struct Undo { ControlId control; int32_t value = 0; uint32_t scale = 1; dc_vf_delta_snapshot curve{}; dc_vf_layout curve_layout{}; dc_fan_snapshot fan{}; std::optional<dc_fan_snapshot> fan_after; std::vector<dc_vf_point> curve_points; PowerSnapshot power; std::vector<Undo> group,completed; std::shared_ptr<const PolicyAnnotationPlan> annotation; bool curve_entry = false; bool core_curve_captured = false; bool advanced_entry = false; AdvancedId advanced{}; dc_clkdom_layout advanced_layout{}; bool rail_entry = false; RailUndo rail{}; std::optional<TimingBatchPlan> catalog_timing; std::optional<IcxProfileReceipt> catalog_icx; std::optional<I2cProfileReceipt> catalog_i2c; std::shared_ptr<const PowerIntegralPlan> catalog_integral; std::optional<VoltagePolicyReceipt> catalog_voltage_policy; std::optional<VoltageTablesReceipt> catalog_voltage_tables; std::optional<VoltageLimitsReceipt> catalog_voltage_limits; std::optional<PowerSavingReceipt> catalog_power_saving; std::optional<ClockGatingReceipt> catalog_clock_gating; std::optional<int32_t> attempted_memory; bool timing_memory_group=false;
        uint64_t max_hold_only=0;
        bool manual_hold=false, takes_hold=false;
        int32_t clock_mode = 0;
    };
    std::vector<Undo> undo_;
    uint64_t hold_request_serial_ = 0;
    bool suppress_undo_ = false;
    bool catalog_grouping_ = false;
    bool catalog_memory_guard_ = false;
    std::optional<I2cProfilePlan> catalog_i2c_plan_;
    bool rail_mode_ = false;
    std::unique_ptr<RailControls> rail_service_;
    bool live_readouts_ = false; // Session::set_live_readouts: the Classic presentation is shown
    // Session::set_policy_readouts: Classic's Power policies section is open. The
    // table is then re-read on an ordinary poll at most once a second (Python
    // POLICY_REFRESH_S); the last capture's time throttles it.
    bool policy_readouts_ = false;
    std::optional<std::chrono::steady_clock::time_point> last_policy_capture_;
    std::unique_ptr<I2cSession> i2c_session_;
    std::function<bool()> discovery_cancelled_;
    std::function<void(const I2cDiscoveryProgress&)> discovery_progress_;
    std::wstring route_cache_path_;
    std::unique_ptr<TuningActions> tuning_;
    std::unique_ptr<TimingTransport> timing_transport_;
    std::unique_ptr<TimingCudaProcess> timing_cuda_;
    std::function<bool()> timing_capture_cancelled_;
    std::unique_ptr<TimingsService> timings_;
    TimingViewData timing_data_;
    std::optional<TimingBatchPlan> timing_undo_; // every timing edit since the last Undo, earliest originals
    enum class TimingOwner { none, vf, legacy };
    TimingOwner timing_owner_=TimingOwner::none;
    ActionResult release_timing_capture_resources() {
        if(timing_cuda_ && timing_cuda_->pending()) {
            const auto stopped=timing_cuda_->stop_capture();
            timing_data_.capture_workload_pending=timing_cuda_->pending();
            if(timing_data_.capture_workload_pending){ActionResult out;out.message=stopped.message+"; CUDA worker exit remains unconfirmed";return out;}
        }
        timing_data_.capture_workload_pending=false;
        if(timings_ && timings_->pending()){ActionResult out;out.message="Timing helper exit remains unconfirmed";return out;}
        return release_timing_hold();
    }
    TimingCaptureAction timing_workload(const TimingCaptureTarget& target,
        const std::shared_ptr<const TimingCaptureControl>& control,
        const std::function<std::optional<TimingBandObservation>()>& observe,
        const std::function<TimingCaptureAction()>& capture) {
        TimingCaptureAction result;
        if(control->stopped()) {result.message="Timing workload cancelled or deadline expired";return result;}
        if(!timing_cuda_) {
            wchar_t filename[32768]{};const auto count=GetModuleFileNameW(nullptr,filename,32768);
            if(!count||count>=32768){result.message="Could not locate the timing CUDA worker";return result;}
            timing_cuda_=make_timing_cuda_process(filename);
        }
        if(!timing_cuda_||timing_cuda_->pending()){result.message="Previous CUDA worker exit is unconfirmed";return result;}
        auto finish=[&]{
            const auto ended=timing_cuda_->stop_capture();
            timing_data_.capture_workload_pending=timing_cuda_->pending();
            if(!ended.ok||timing_data_.capture_workload_pending){result.ok=false;result.message+="; "+ended.message;}
            if(result.ok)try{
                (void)observe(); // Cleanup may outlive the last captured identity/helper bracket.
                if(control->stopped())throw std::runtime_error("Capture cancelled or deadline expired during CUDA cleanup");
            }catch(const std::exception& error){result.ok=false;result.message+="; "+std::string(error.what());}
            return result;
        };
        try {
            // Target/helper identity is checked before launch and every sample.
            (void)observe();
            if(control->stopped()){result.message="Timing workload cancelled before launch";return result;}
            if(!timing_cuda_->start(target.slot,control->remaining_ms(60000),result.message))return finish();
            using Clock=TimingCaptureControl::Clock;
            const auto startup=std::min(control->deadline,Clock::now()+std::chrono::seconds(15));
            auto running=[&]{const auto state=timing_cuda_->poll();
                if(state.finished||!timing_cuda_->pending())throw std::runtime_error(state.message.empty()?"CUDA workload ended early":state.message);
                return state.copying;};
            auto pause=[&](unsigned ms){const auto end=std::min(control->deadline,Clock::now()+std::chrono::milliseconds(ms));
                while(Clock::now()<end&&!control->stopped()){if(!running())throw std::runtime_error("CUDA workload stopped copying");std::this_thread::sleep_for(std::chrono::milliseconds(10));}};
            bool copying=false;
            while(!control->stopped()&&Clock::now()<startup){if(running()){copying=true;break;}std::this_thread::sleep_for(std::chrono::milliseconds(10));}
            if(!copying)throw std::runtime_error(control->stopped()?"CUDA startup cancelled or timed out":"CUDA workload did not start within fifteen seconds");
            const auto settle=std::min(control->deadline,Clock::now()+std::chrono::seconds(15));
            std::optional<uint32_t> previous;unsigned stable=0;
            while(!control->stopped()&&Clock::now()<settle){
                if(!running())throw std::runtime_error("CUDA workload stopped before timing capture");
                const auto sample=observe();const auto memory=sample?sample->memory_mhz:std::optional<uint32_t>{};
                if(memory&&*memory>0&&previous&&*memory==*previous)++stable;else stable=0;
                previous=memory;if(stable>=2)break;pause(400);
            }
            if(control->stopped())throw std::runtime_error("CUDA timing capture cancelled or deadline expired");
            if(stable<2)throw std::runtime_error("Memory clock did not settle during CUDA workload");
            if(!running())throw std::runtime_error("CUDA workload ended before timing capture");
            result=capture();
            if(control->stopped()||!running()){result.ok=false;result.message+="; CUDA workload ended, was cancelled or expired during capture";}
            return finish();
        }catch(const std::exception& e){result.ok=false;result.message=e.what();return finish();}
    }
    ActionResult release_timing_hold() {
        ActionResult out; out.ok=true;
        if(timing_owner_==TimingOwner::vf) out=release_hold();
        if(timing_owner_==TimingOwner::legacy) out=release_frequency();
        if(out.ok) timing_owner_=TimingOwner::none;
        timing_data_.capture_hold_pending=timing_owner_!=TimingOwner::none;
        return out;
    }
    ActionResult capture_p0(const Command& cmd) {
        ActionResult out;
        if(!timings_ || !timing_transport_){out.message="Choose the timing helper first";return out;}
        if(timing_owner_!=TimingOwner::none){out.message="Release the previous temporary timing hold first";return out;}
        if(timing_cuda_&&timing_cuda_->pending()){out.message="Confirm the previous CUDA worker exit first";return out;}
        auto control=std::make_shared<TimingCaptureControl>();
        control->deadline=TimingCaptureControl::Clock::now()+std::chrono::seconds(60);control->cancelled=timing_capture_cancelled_;
        if(control->stopped()){out.message="Timing capture cancelled before starting";return out;}
        timing_transport_->set_capture_control(control);
        struct ClearControl {TimingTransport& transport;~ClearControl(){transport.set_capture_control({});}} clear{*timing_transport_};
        timing_data_.capture_diagnostic.reset();timing_data_.capture_method=TimingCaptureMethod::none;
        timing_data_.snapshot.ok=false;timing_data_.snapshot.message="Fresh timing capture pending";
        timing_data_.preview.reset();timing_data_.batch_preview.reset();++timing_data_.capture_revision;
        std::string helper_error;
        if(!timing_transport_->pin(helper_error)){out.message=helper_error;return out;}
        struct Unpin {TimingTransport& transport;~Unpin(){transport.unpin();}} pin{*timing_transport_};
        // Establish helper/target/layout readiness before requesting any hold.
        auto initial=timings_->capture_pinned();
        if(!initial.ok){out.message=initial.message;return out;}
        timing_data_.capture_diagnostic=initial;
        const TimingCaptureTarget target{cmd.timing_generation,opened_.uuid,opened_.slot,timing_transport_->token()};
        bool hold_attempted=false;
        TimingCaptureCallbacks callbacks;
        callbacks.observe=[&]() -> std::optional<TimingBandObservation> {
            dc_gpu_identity id{};std::string why;
            if(!identity(id) || !timing_transport_->unchanged(why)) throw std::runtime_error("GPU identity or timing helper changed");
            dc_telemetry t{};t.size=sizeof(t);dc_capabilities caps{};caps.size=sizeof(caps);
            if(retry(api_.telemetry,gpu_,&t)!=DC_OK || retry(api_.capabilities,gpu_,&caps)!=DC_OK) return {};
            TimingBandObservation observation;observation.target=target;
            if(t.present&DC_T_PSTATE)observation.pstate=t.pstate;
            if(t.present&DC_T_MEM)observation.memory_mhz=t.mem;
            if(t.present&DC_T_MEM_OFF)observation.memory_offset_raw=t.mem_off;
            if(caps.mem_clock_count && caps.mem_clock_count<=512) observation.top_memory_mhz=*std::max_element(caps.mem_clocks,caps.mem_clocks+caps.mem_clock_count);
            return observation;
        };
        callbacks.hold_state=[&] {
            if(i2c_session_&&i2c_session_->holds_clock())return TimingHoldState::foreign;
            const auto t=tuning_?tuning_->state():TuningState{};
            if(t.recovery || t.headroom || (t.owned&&!t.confirmed))return TimingHoldState::uncertain;
            if(t.owned)return TimingHoldState::owned;
            const auto f=frequency_?frequency_->read():FrequencyLockData{};
            if(f.ownership.recovery || (f.ownership.needs_cleanup()&&!f.ownership.confirmed))return TimingHoldState::uncertain;
            if(f.ownership.confirmed)return TimingHoldState::owned;
            if(f.current)return TimingHoldState::foreign;
            if(!opened_.nvapi_ok)return TimingHoldState::none;
            dc_vf_lock_status vf{};dc_clk_lock_status clock{};
            const auto vs=api_.tuning.vf_status?retry(api_.tuning.vf_status,gpu_,0,0u,&vf):DC_E_UNAVAILABLE;
            const auto cs=api_.tuning.clock_status?retry(api_.tuning.clock_status,gpu_,&clock):DC_E_UNAVAILABLE;
            if((vs!=DC_OK&&vs!=DC_E_UNAVAILABLE)||(cs!=DC_OK&&cs!=DC_E_UNAVAILABLE)||vf.error[0]||clock.error[0])return TimingHoldState::uncertain;
            return vf.locked||clock.locked ? TimingHoldState::foreign : TimingHoldState::none;
        };
        callbacks.acquire=[&] {
            TimingHoldAcquire result;
            if(frequency_&&frequency_->data().legacy_known&&frequency_->data().legacy_available){
                hold_attempted=true;
                timing_owner_=TimingOwner::legacy;
                const auto held=frequency_->hold_legacy_p0();
                result.confirmed=held.ok;result.cleanup_required=frequency_->needs_cleanup();result.message=held.message;
                if(!result.cleanup_required)timing_owner_=TimingOwner::none;
                return result;
            }
            dc_vf_delta_snapshot snapshot{};std::vector<dc_vf_point> points;std::string why;
            if(!tuning_ || !std::isfinite(cmd.curve_cap_mv) || cmd.curve_cap_mv<=0 || !curve_table(snapshot,points,why)) {result.message="Current V/F curve unavailable: "+why;return result;}
            const dc_vf_point* selected=nullptr;
            for(const auto& point:points)if(std::isfinite(point.volt_mv)&&point.volt_mv>0&&point.volt_mv<=cmd.curve_cap_mv&&(!selected||point.volt_mv>selected->volt_mv))selected=&point;
            bool xoc=false;
            if(!selected||selected->volt_mv*1000>UINT32_MAX||!effective_xoc(xoc)){result.message="No qualified V/F point at or below the selected cap";return result;}
            timing_owner_=TimingOwner::vf;
            hold_attempted=true;
            const auto held=tuning_->hold(6,static_cast<uint32_t>(std::llround(selected->volt_mv*1000)),false,0,xoc);
            result.confirmed=held.ok;result.cleanup_required=tuning_->state().maintenance_needed();result.message=held.message;
            if(!result.cleanup_required)timing_owner_=TimingOwner::none;
            return result;
        };
        callbacks.release=[&]{if(timings_->pending())return TimingCaptureAction{false,"Timing helper exit is unconfirmed; temporary hold retained"};const auto released=release_timing_hold();return TimingCaptureAction{released.ok,released.message};};
        std::optional<TimingSnapshot> candidate;
        const auto capture=[&](bool loaded){auto fresh=timings_->capture_pinned();
            const bool state=fresh.pstate_before&&fresh.pstate_after&&fresh.pstate_before==fresh.pstate_after&&
                (*fresh.pstate_before==0||(loaded&&*fresh.pstate_before==2));
            const bool qualified=fresh.ok&&fresh.top_band&&state;
            if(fresh.ok)timing_data_.capture_diagnostic=fresh;
            if(qualified)candidate=fresh;
            return TimingCaptureAction{qualified,qualified?"Timings captured in stable P"+std::to_string(*fresh.pstate_before):fresh.message+"; raw diagnostic only, current top memory band unqualified",fresh.ok};};
        callbacks.capture=[&]{return capture(false);};
        callbacks.capture_loaded=[&]{return capture(true);};
        callbacks.workload=[&](const auto& action){return timing_workload(target,control,callbacks.observe,action);};
        callbacks.sleep_ms=[](unsigned ms){std::this_thread::sleep_for(std::chrono::milliseconds(ms));};
        const auto result=capture_qualified_timings(target,callbacks,{cmd.timing_allow_hold,control});
        timing_data_.capture_method=result.method;
        if(result.ok&&candidate)timing_data_.snapshot=std::move(*candidate);
        out.ok=result.ok;out.may_have_changed=hold_attempted;out.message=result.message;
        if(hold_attempted&&!result.cleanup_pending)out.message+="; temporary hold released";
        timing_data_.capture_hold_pending=result.cleanup_pending;
        if(!result.ok)timing_data_.snapshot.ok=false;
        return out;
    }
    // A hold-only entry whose hold is gone has nothing left to restore.
    static bool hold_only_entry(const Undo& u) { return u.max_hold_only && u.group.empty() && u.completed.empty() && !u.annotation; }
    bool released_hold_entry(const Undo& u) const { return hold_only_entry(u) && (u.max_hold_only!=hold_request_serial_ || !hold_owned()); }
    // A catalog apply groups its entries by index, so nothing is dropped while it runs.
    void drop_released_hold_entries() { if (catalog_grouping_) return; undo_.erase(std::remove_if(undo_.begin(),undo_.end(),[this](const Undo& u){ return released_hold_entry(u); }),undo_.end()); }
    // Released hold entries go first. A hold's own entry never displaces a restorable one, so
    // the stack may hold 33 until the hold's release removes it or the next write trims it.
    // trim=false leaves the trim to a caller that learns only later whether its entry just holds.
    void remember(const Undo& u, bool trim=true) {
        if (suppress_undo_) return;
        if (!catalog_grouping_) { drop_released_hold_entries(); while (trim && !hold_only_entry(u) && undo_.size() >= 32) undo_.erase(undo_.begin()); }
        undo_.push_back(u);
    }
    const char* label(ControlId c) const { switch (c) { case ControlId::core: return "core offset"; case ControlId::memory: return "memory offset"; case ControlId::fan: return "fan"; case ControlId::boost: return "voltage boost"; case ControlId::power: return "board power"; default: return "profile"; } }
    bool capture_fan(dc_fan_snapshot& snap) {
        dc_fan_state state{}; state.size = sizeof(state);
        if (retry(api_.fan_state, gpu_, &state) != DC_OK || !state.count || state.count > 32 || !state.source[0] || !std::memchr(state.source, 0, sizeof(state.source))) return false;
        snap = {}; snap.size = sizeof(snap); snap.is_mapping = 1; std::memcpy(snap.source, state.source, sizeof(snap.source)); snap.count = state.count;
        for (uint32_t i = 0; i < state.count; ++i) { const auto& a = state.fans[i]; auto& b = snap.fans[i]; if (a.level > 100 || (a.manual != 0 && a.manual != 1)) return false; for (uint32_t j = 0; j < i; ++j) if (state.fans[j].id == a.id) return false; b.has_manual = b.has_id = b.level_valid = b.has_policy = 1; b.manual = a.manual; b.id = a.id; b.level = static_cast<int32_t>(a.level); b.policy = a.policy; }
        return true;
    }
    static bool same_fans(const dc_fan_snapshot& a, const dc_fan_snapshot& b) {
        if (!a.count || a.count != b.count || std::strcmp(a.source, b.source)) return false;
        return std::all_of(a.fans, a.fans + a.count, [&](const auto& x) { return std::any_of(b.fans, b.fans + b.count, [&](const auto& y) {
            return x.id == y.id && x.manual == y.manual && x.policy == y.policy && (!x.manual || x.level == y.level); }); });
    }
    bool capture_curve(dc_vf_delta_snapshot& snap) {
        snap = {}; snap.size = sizeof(snap);
        if (retry(api_.snapshot, gpu_, &snap) != DC_OK || !snap.count || snap.count > DC_VFP_POINTS || !snap.freq_div) return false;
        for (uint32_t i = 0; i < snap.count; ++i) for (uint32_t j = 0; j < i; ++j) if (snap.deltas[i].idx == snap.deltas[j].idx) return false;
        return true;
    }
    bool same_curve(const dc_vf_delta_snapshot& a, const dc_vf_delta_snapshot& b) { if (a.count != b.count || a.freq_div != b.freq_div) return false; for (uint32_t i = 0; i < a.count; ++i) { bool found = false; for (uint32_t j = 0; j < b.count; ++j) if (a.deltas[i].idx == b.deltas[j].idx && a.deltas[i].delta_khz == b.deltas[j].delta_khz) { found = true; break; } if (!found) return false; } return true; }

#ifdef _WIN32
#endif
    bool valid() const { return api_.abi_version && api_.abi_version() == DC_ABI_VERSION && api_.enumerate && api_.open && api_.close && api_.identity; }
    bool identity(dc_gpu_identity& id) {
        id = {}; id.size = sizeof(id);
        if (retry(api_.identity, gpu_, &id) != DC_OK) return false;
        if (!same_identity(opened_, id)) { invalidate_discovery(); return false; }
        if (clock_driver_ != id.driver || clock_vbios_ != id.vbios) {
            invalidate_discovery(); clock_driver_ = id.driver; clock_vbios_ = id.vbios;
        }
        return true;
    }
    void failure(ControlState& c, bool absent, const char* text) {
        c.availability = absent ? Availability::unsupported : Availability::transient;
        c.detail = text;
    }
    bool current_xoc(bool& xoc) {
        int32_t msvdd = 0, voltage = 0;
        if (!api_.clkdom_flags || retry(api_.clkdom_flags, gpu_, &msvdd, &voltage) != DC_OK || (msvdd != 0 && msvdd != 1) || (voltage != 0 && voltage != 1) || msvdd != voltage) return false;
        xoc = voltage != 0; return true;
    }
    bool effective_xoc(bool& xoc) { xoc = false; return !api_.clkdom_flags || current_xoc(xoc); }
    enum class PowerRange { active, nominal, xoc };
    std::optional<BoardPowerBounds> read_board_power_bounds(dc_cl_statics& st, bool* unsupported = nullptr, PowerRange range = PowerRange::active) {
        if (unsupported) *unsupported = !api_.power_bounds;
        bool xoc = range == PowerRange::xoc;
        int64_t low = 0, high = 0;
        dc_error error{};
        error.size = sizeof(error);
        if (!api_.power_bounds || (range == PowerRange::active && !effective_xoc(xoc))) return std::nullopt;
        const auto status = api_.power_bounds(gpu_, &st, xoc ? 1 : 0, &low, &high, &error);
        if (status != DC_OK) {
            if (unsupported) *unsupported = status == DC_E_UNAVAILABLE && error.kind == DC_ERR_UNSUPPORTED;
            return std::nullopt;
        }
        low = std::max<int64_t>(1, low);
        high = std::min<int64_t>(UINT32_MAX - 1, high);
        if (low > high) return std::nullopt;
        return BoardPowerBounds{low, high, xoc};
    }
    std::string xoc_power_range_note(const BoardPowerBounds& bounds) {
        if (!bounds.xoc) return {};
        const bool extended = bounds.high_mw >= DC_PL_XOC_MAX_MW;
        std::string note = (extended ? "XOC configured request range is " : "XOC power range on this adapter is limited to ")
            + bounds.description() + ".";
        // Bounds already probed the extended route. Read its cached diagnostic without issuing another escape.
        if (api_.cpc_live_state) {
            auto cached = std::make_unique<dc_cpc_live_state>();
            cached->size = sizeof(*cached);
            cached->last.size = sizeof(cached->last);
            cached->last.metadata.size = sizeof(cached->last.metadata);
            cached->last.arbitration.size = sizeof(cached->last.arbitration);
            if (api_.cpc_live_state(gpu_, cached.get()) == DC_OK && cached->has_error && cached->error[0]
                && std::memchr(cached->error, 0, sizeof(cached->error))) {
                if (extended && cached->has_last) note += " Showing the last known controller range. Latest read failed.";
                note += " " + std::string(cached->error);
            }
        }
        if (verified_xoc_request_mw_) {
            std::ostringstream measured;
            measured.imbue(std::locale::classic());
            measured.precision(10);
            measured << " Last XOC request written and read back in this session was "
                     << *verified_xoc_request_mw_ / 1000.0 << " W.";
            note += measured.str();
        }
        return note;
    }
    std::optional<uint32_t> read_board_request(dc_cl_statics& st) {
        if (!api_.power) return std::nullopt;
        for (int attempt = 0; attempt < 2; ++attempt) {
            int32_t has = 0;
            uint32_t value = 0;
            dc_error error{};
            error.size = sizeof(error);
            if (api_.power(gpu_, &st, &has, &value, &error) == DC_OK && has && value && value < UINT32_MAX)
                return value;
        }
        return std::nullopt;
    }
    std::optional<uint32_t> read_nvml_board_request() {
        if (!api_.power_read_nvml) return std::nullopt;
        for (int attempt = 0; attempt < 2; ++attempt) {
            int32_t has = 0;
            uint32_t value = 0;
            if (api_.power_read_nvml(gpu_, &has, &value) == DC_OK && has == 1 &&
                value > 0 && value < UINT32_MAX) return value;
        }
        return std::nullopt;
    }
    std::optional<BoardPowerBounds> read_nominal_nvml_bounds(std::string* why = nullptr, bool* transient = nullptr) {
        if (transient) *transient = false;
        if (!api_.power_nvml_bounds) { if (why) *why = "NVML board bounds interface unavailable"; return std::nullopt; }
        for (int attempt = 0; attempt < 2; ++attempt) {
            int64_t low = 0, high = 0;
            dc_error error{}; error.size = sizeof(error);
            const auto status = api_.power_nvml_bounds(gpu_, &low, &high, &error);
            if (status == DC_OK && low > 0 && low <= high && high < UINT32_MAX)
                return BoardPowerBounds{low, high, false};
            if (status != DC_E_UNAVAILABLE || error.kind != DC_ERR_TRANSIENT) {
                if (why) *why = error.message[0] ? error.message : "NVML board bounds unavailable";
                return std::nullopt;
            }
        }
        if (transient) *transient = true;
        if (why) *why = "NVML board bounds temporarily unreadable";
        return std::nullopt;
    }
    bool power_bounds_api() const { return api_.power && api_.capabilities && api_.power_bounds; }
    bool nominal_power_api() const { return api_.lock && api_.unlock && api_.power_nvml_bounds && api_.power_read_nvml && api_.power_set_nvml; }
    bool power_capture_api() const { return power_bounds_api() && api_.lock && api_.unlock && api_.policy_read && api_.pins_get; }
    bool power_api() const { return power_capture_api() && api_.power_set && api_.power_message && api_.policy_set && api_.policy_message && api_.pins_set; }
    dc_cl_statics power_statics() {
        dc_cl_statics st{}; st.size = sizeof(st); dc_capabilities caps{}; caps.size = sizeof(caps);
        if (api_.capabilities && retry(api_.capabilities, gpu_, &caps) == DC_OK) {
            if (caps.present & DC_C_PL_MIN) { st.pl_min_state = DC_CL_STATIC_VALUE; st.pl_min_mw = caps.pl_min_mw; }
            if (caps.present & DC_C_PL_MAX) { st.pl_max_state = DC_CL_STATIC_VALUE; st.pl_max_mw = caps.pl_max_mw; }
            if (caps.present & DC_C_PL_DEF) { st.pl_def_state = DC_CL_STATIC_VALUE; st.pl_def_mw = caps.pl_def_mw; }
        }
        return st;
    }
    struct PolicyInputs { Client* client; dc_cl_statics statics; };
    static int32_t DC_CALL confirm_clamp(void* context, uint32_t, uint32_t, uint32_t, const uint32_t* info, uint32_t info_count, const uint32_t* control, uint32_t control_count) {
        auto* self = static_cast<Client*>(context);
        if (!self || !self->api_.cpc_live_read || !info || !control || info_count > DC_CPC_NATIVE_INFO_MAX / 4 || control_count > DC_CPC_NATIVE_CONTROL_MAX / 4) return 0;
        dc_cpc_observation observation{}; observation.size = sizeof(observation); observation.metadata.size = sizeof(observation.metadata); observation.arbitration.size = sizeof(observation.arbitration);
        dc_error error{}; error.size = sizeof(error);
        if (self->api_.cpc_live_read(self->gpu_, &observation, &error) != DC_OK) return 0;
        const auto& metadata = observation.metadata;
        return metadata.role_info_size > 4 && metadata.role_info[4] == 0x30 && observation.requested_mw > metadata.maximum_mw &&
            metadata.native_info_size == info_count * 4 && observation.native_control_size == control_count * 4 &&
            std::memcmp(metadata.native_info, info, metadata.native_info_size) == 0 && std::memcmp(observation.native_control, control, observation.native_control_size) == 0;
    }
    static int32_t DC_CALL policy_inputs(void* context, int32_t* has, int64_t* mw, dc_cl_statics* st) {
        auto* in = static_cast<PolicyInputs*>(context); uint32_t value = 0; dc_error err{}; err.size = sizeof(err);
        *st = in->statics; if (in->client->api_.power(in->client->gpu_, st, has, &value, &err) != DC_OK) return 1;
        *mw = value; in->statics = *st; return 0;
    }
    enum class PowerCaptureFailure { other, unsupported_nominal, transient_table, transient_nominal };
    bool power_capture(PowerSnapshot& out, std::string& why, bool allow_nominal = false,
                       PowerCaptureFailure* failure = nullptr) {
        if (allow_nominal && pre_pascal_architecture()) {
            if (!nominal_power_api()) { why = "NVML board control interfaces unavailable"; return false; }
            dc_gpu_identity id{};
            if (!identity(id)) { why = "GPU identity changed or is unreadable"; return false; }
            bool transient = false;
            const auto bounds = read_nominal_nvml_bounds(&why, &transient);
            if (!bounds) {
                if (failure && transient) *failure = PowerCaptureFailure::transient_nominal;
                return false;
            }
            const auto board = read_nvml_board_request();
            if (!board || !bounds->contains(*board)) {
                why = board ? "NVML board request is outside its current writable range" :
                              "NVML board request unreadable";
                if (failure && !board) *failure = PowerCaptureFailure::transient_nominal;
                return false;
            }
            out = {};
            out.board = *board;
            out.nominal_only = bounds;
            return true;
        }
        if (!power_capture_api()) { why = "Power policy read interfaces unavailable"; return false; }
        dc_cl_statics st{};
        std::optional<uint32_t> board;
        uint32_t ids[32]{}; int64_t values[32]{}; uint32_t pins = 0;
        const auto read_inputs = [&] {
            dc_gpu_identity id{}; if (!identity(id)) { why = "GPU identity changed or is unreadable"; return false; }
            st = power_statics();
            board = read_board_request(st);
            if (!board) { why = "Configured board request unavailable"; return false; }
            if (api_.pins_get(gpu_, ids, values, 32, &pins) != DC_OK || pins > 32) { why = "Power policy pins unavailable"; return false; }
            return true;
        };
        if (!read_inputs()) return false;
        dc_error error{};
        dc_policy_row rows[32]{};
        uint32_t count = 0;
        const auto read_table = [&] {
            for (auto& row : rows) { row = {}; row.size = sizeof(row); }
            count = 0;
            error = {};
            error.size = sizeof(error);
            PolicyInputs inputs{this, st};
            return api_.policy_read(gpu_, confirm_clamp, this, policy_inputs, &inputs, rows, 32u, &count, &error);
        };
        auto status = read_table();
        const auto transient = [&] { return status == DC_E_UNAVAILABLE && error.kind == DC_ERR_TRANSIENT; };
        std::string issued_failure;
        if (status != DC_OK) {
            if (transient()) {
                if (error.has_ntstatus) issued_failure = error.message;
                // Refresh the board request and pins together with the retried table.
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                if (!read_inputs()) {
                    if (!issued_failure.empty()) why = issued_failure + "; retry: " + why;
                    return false;
                }
            }
            status = read_table();
        }
        if (status != DC_OK) {
            const bool unsupported = status == DC_E_FAILED && error.kind == DC_ERR_UNSUPPORTED;
            if (failure && unsupported) *failure = PowerCaptureFailure::unsupported_nominal;
            if (failure && transient()) *failure = PowerCaptureFailure::transient_table;
            if (allow_nominal && unsupported &&
                count == 0 && pins == 0 && api_.power_set_nvml) {
                const auto nominal = read_board_power_bounds(st, nullptr, PowerRange::nominal);
                if (nominal && nominal->contains(*board)) {
                    out = {};
                    out.board = *board;
                    out.nominal_only = nominal;
                    return true;
                }
            }
            why = error.message[0] ? error.message : "Could not read the power policy table";
            if (transient() && !error.has_ntstatus && !issued_failure.empty() && why != issued_failure)
                why = issued_failure + "; retry: " + why;
            return false;
        }
        if (!power_api()) { why = "Power policy write interfaces unavailable"; return false; }
        if (!count || count > 32) {
            why = !count ? "The driver returned an empty power policy table" : "Power policy count exceeds the supported table size";
            return false;
        }
        for (uint32_t i = 0; i < count; ++i) {
            const auto& r = rows[i];
            if (r.policy >= 32 || r.type > 255 || r.channel > 255 || (r.unit != -1 && r.unit != 0 && r.unit != 1) || r.minimum < 0 || r.maximum > UINT32_MAX || r.minimum > r.maximum || r.requested < 0 || r.requested > UINT32_MAX) { why = "Power policy geometry invalid"; return false; }
            for (uint32_t j = 0; j < i; ++j) if (rows[j].policy == r.policy) { why = "Duplicate power policy"; return false; }
        }
        for (uint32_t i = 0; i < pins; ++i) { bool found = false; for (uint32_t j = 0; j < count; ++j) if (rows[j].policy == ids[i]) found = true; if (!found || ids[i] >= 32 || values[i] < 0 || values[i] >= UINT32_MAX) { why = "Power policy pin cannot be restored"; return false; } for (uint32_t j = 0; j < i; ++j) if (ids[j] == ids[i]) { why = "Duplicate power policy pin"; return false; } }
        out.board = *board; out.rows.assign(rows, rows + count); out.pin_ids.assign(ids, ids + pins); out.pin_values.assign(values, values + pins);
        std::sort(out.rows.begin(), out.rows.end(), [](const dc_policy_row& a, const dc_policy_row& b) { return a.policy < b.policy; }); return true;
    }
    bool power_geometry(const PowerSnapshot& saved, const PowerSnapshot& now) {
        if (saved.nominal_only.has_value() != now.nominal_only.has_value() || saved.rows.size() != now.rows.size()) return false;
        for (size_t i = 0; i < saved.rows.size(); ++i) { const auto& a = saved.rows[i]; const auto& b = now.rows[i]; if (a.policy != b.policy || a.type != b.type || a.channel != b.channel || a.unit != b.unit || a.board != b.board) return false;
            // A named current above its own maximum is recognised only when the core confirms it,
            // so a row saved unconfirmed in that state may be named later.
            if (a.named_current != b.named_current && !(!a.named_current && b.named_current && a.unit == 1 && a.requested > a.maximum)) return false; }
        return true;
    }
    std::string power_write_message(bool policy, char* initial, size_t needed, size_t capacity) {
        if (needed <= capacity) return initial;
        if (needed > 1024 * 1024) return std::string(initial) + " (message truncated)";
        std::vector<char> text(needed); size_t full = 0;
        auto getter = policy ? api_.policy_message : api_.power_message;
        if (getter(gpu_, text.data(), text.size(), &full) != DC_OK) return std::string(initial) + " (message truncated)";
        return text.data();
    }
    bool set_board(uint32_t mw, std::string& message) {
        dc_cl_statics st = power_statics(); int32_t ok = 0; char text[4096]{}; size_t needed = 0;
        bool xoc = false; if (!effective_xoc(xoc)) { message = "XOC session state unreadable; no power write issued"; return false; } dc_status status = api_.power_set(gpu_, &st, mw, xoc ? 1 : 0, &ok, text, sizeof(text), &needed);
        message = power_write_message(false, text, needed, sizeof(text)); return status == DC_OK && ok;
    }
    // Asks the core for the request the board already holds, with XOC off. For a value outside the
    // nominal range the core dispatches no board request; it only returns unnamed current policies
    // above their own maximum to it.
    bool recheck_board(uint32_t mw, std::string& message) {
        dc_cl_statics st = power_statics(); int32_t ok = 0; char text[4096]{}; size_t needed = 0;
        const dc_status status = api_.power_set(gpu_, &st, mw, 0, &ok, text, sizeof(text), &needed);
        message = power_write_message(false, text, needed, sizeof(text)); return status == DC_OK && ok;
    }
    bool set_nominal_board(uint32_t mw, const BoardPowerBounds& bounds, std::string& message) {
        if (!api_.power_set_nvml || !bounds.contains(mw)) { message = "Request outside the qualified NVML board range"; return false; }
        if (pre_pascal_architecture()) {
            const auto fresh = read_nominal_nvml_bounds();
            if (!fresh || !fresh->contains(mw)) {
                message = "NVML board bounds changed or became unreadable; no write issued";
                return false;
            }
        }
        dc_cl_statics st = power_statics();
        dc_outcome outcome{};
        int32_t has = 0;
        uint32_t got = 0;
        const auto status = api_.power_set_nvml(gpu_, &st, mw, &outcome, &has, &got);
        message = outcome.message;
        return status == DC_OK && outcome.ok == 1 && has == 1 && got == mw;
    }
    bool set_policy(const dc_policy_row& row, std::string& message, bool pin = false) {
        PolicyInputs inputs{this, power_statics()}; int32_t ok = 0; char text[4096]{}; size_t needed = 0;
        dc_status status = api_.policy_set(gpu_, confirm_clamp, this, policy_inputs, &inputs, row.policy, 1, row.requested, pin ? 1 : 0, row.named_current, &ok, text, sizeof(text), &needed);
        message = power_write_message(true, text, needed, sizeof(text)); return status == DC_OK && ok;
    }
    static bool binding_matches(const Command& cmd, const std::string& actual) { return !cmd.expected_binding || cmd.expected_binding->empty() || *cmd.expected_binding == actual; }
    static std::string policy_binding(const dc_policy_row& row) {
        std::ostringstream out; out.imbue(std::locale::classic());
        out << "policy:" << row.policy << ':' << row.type << ':' << row.channel << ':' << row.unit << ':' << row.minimum << ':' << row.maximum << ':' << row.board << ':' << row.named_current;
        return out.str();
    }
    static int32_t DC_CALL annotation_inputs(void*,int32_t* has,int64_t* mw,dc_cl_statics* st) {
        // Labels need only reported row identity, not a board request or setter.
        *has=0;*mw=0;*st={};st->size=sizeof(*st);
        st->pl_min_state=st->pl_def_state=st->pl_max_state=DC_CL_STATIC_NONE;
        return 0;
    }
    ScopedSnapshot annotation_capture() {
        if(!api_.lock||!api_.unlock||!api_.policy_read||api_.lock(gpu_)!=DC_OK)
            throw std::runtime_error("Fresh policy metadata interface unavailable");
        struct Unlock {CoreApi& api;dc_gpu* gpu;~Unlock(){api.unlock(gpu);}} unlock{api_,gpu_};
        dc_gpu_identity id{};if(!identity(id)||!id.uuid[0])throw std::runtime_error("Fresh annotation adapter identity unavailable");
        ScopedSnapshot snapshot;snapshot.target={id.uuid,id.slot};
        dc_policy_row rows[32]{};for(auto& row:rows)row.size=sizeof(row);
        uint32_t count=0;dc_error error{};error.size=sizeof(error);
        if(retry(api_.policy_read,gpu_,confirm_clamp,static_cast<void*>(this),annotation_inputs,static_cast<void*>(nullptr),rows,32u,&count,&error)!=DC_OK||count>32)
            throw std::runtime_error("Fresh policy identity table unavailable; existing labels preserved");
        std::set<uint32_t> seen;
        for(uint32_t i=0;i<count;++i){const auto& r=rows[i];
            if(r.policy>=32||r.channel>255||r.type>255||!seen.insert(r.policy).second)
                throw std::runtime_error("Policy annotation identities are malformed or duplicated");
            ScopedCurrent row;row.key=ScopedKey::policy_request(r.policy);row.binding=policy_binding(r);
            row.channel=r.channel;row.policy_type=r.type;row.fresh=true;row.writable=false;
            snapshot.entries.push_back(std::move(row));
        }
        if(!identity(id))throw std::runtime_error("Annotation adapter changed during metadata read");
        return snapshot;
    }
    static bool annotation_only(const ProfileJson& document) {
        const auto info=inspect_profile(document);
        return info.valid&&info.targets==std::vector<std::string>{"annotation:power"};
    }
    static std::string board_binding(const PowerSnapshot& power) {
        std::ostringstream binding; binding.imbue(std::locale::classic()); binding << "board";
        for (const auto& row : power.rows) binding << ':' << row.policy << ':' << row.type << ':' << row.channel << ':' << row.unit << ':' << row.board << ':' << row.named_current;
        return binding.str();
    }
    static std::string power_state_token(const PowerSnapshot& power) {
        std::ostringstream out; out.imbue(std::locale::classic()); out << board_binding(power) << ':' << power.board;
        for (const auto& row : power.rows) out << ':' << row.policy << ':' << row.requested;
        // Pin order is not meaningful; compare its canonical mapping.
        std::vector<std::pair<uint32_t, int64_t>> pins;
        for (size_t i = 0; i < power.pin_ids.size(); ++i) pins.emplace_back(power.pin_ids[i], power.pin_values[i]);
        std::sort(pins.begin(), pins.end()); for (const auto& pin : pins) out << ":pin:" << pin.first << ':' << pin.second;
        return out.str();
    }
    // Unnamed currents only: the core returns those to their maximum, and leaves named ones as derived.
    static bool current_above_maximum(const PowerSnapshot& power) {
        return std::any_of(power.rows.begin(), power.rows.end(), [](const dc_policy_row& row) {
            return !row.named_current && row.unit == 1 && row.consistent && !row.board && row.maximum > 0 && row.minimum <= row.maximum &&
                   row.requested > row.maximum && row.requested < UINT32_MAX;
        });
    }
    // A named current above its own maximum was derived by the driver from the board request. It
    // is not restored or saved as a request; a board request derives it again.
    static bool derived_named(const dc_policy_row& row) {
        return row.named_current && row.unit == 1 && row.consistent && !row.board && row.maximum > 0 && row.minimum <= row.maximum &&
               row.requested > row.maximum && row.requested < UINT32_MAX;
    }
    static bool pinned_policy(const PowerSnapshot& power, uint32_t policy) {
        return std::find(power.pin_ids.begin(), power.pin_ids.end(), policy) != power.pin_ids.end();
    }
    std::string policy_name(uint32_t policy) const {
        for (const auto& row : last_.power_policies) if (row.id == policy && !row.label.empty()) return row.label;
        return "Policy " + std::to_string(policy);
    }
    std::string policy_names(const std::vector<uint32_t>& policies) const {
        std::string names; for (const auto policy : policies) names += (names.empty() ? "" : ", ") + policy_name(policy); return names;
    }
    static bool selected_policy(const PowerSnapshot& power, uint32_t policy) {
        return (power.selected_policy && *power.selected_policy == policy) || std::find(power.selected_policies.begin(), power.selected_policies.end(), policy) != power.selected_policies.end();
    }
    static bool same_unselected_pins(const PowerSnapshot& saved, const PowerSnapshot& current) {
        for (size_t i = 0; i < saved.pin_ids.size(); ++i) if (!selected_policy(saved, saved.pin_ids[i])) {
            const auto it = std::find(current.pin_ids.begin(), current.pin_ids.end(), saved.pin_ids[i]);
            if (it == current.pin_ids.end() || current.pin_values[static_cast<size_t>(it - current.pin_ids.begin())] != saved.pin_values[i]) return false;
        }
        // A pin added since the capture is a change, unless its row was then an unpinned derived named
        // current. That row is never selected, so Undo drops the pin and leaves the row as it is.
        for (auto id : current.pin_ids) if (!selected_policy(saved, id) && std::find(saved.pin_ids.begin(), saved.pin_ids.end(), id) == saved.pin_ids.end()) {
            const auto row = std::find_if(saved.rows.begin(), saved.rows.end(), [&](const dc_policy_row& r) { return r.policy == id; });
            if (row == saved.rows.end() || !derived_named(*row)) return false;
        }
        return true;
    }
    static std::string advanced_binding(AdvancedId id, const dc_clkdom_layout& layout, int32_t observed_mode) {
        std::ostringstream out; out.imbue(std::locale::classic());
        out << "clock:" << static_cast<int>(id.kind) << ':' << id.domain << ':' << layout.version << ':' << layout.block_size << ':' << layout.header << ':' << layout.stride << ':' << layout.mask_dword << ':' << layout.mode << ':' << layout.freq_khz << ':' << layout.has_nvvdd_uv << ':' << layout.nvvdd_uv << ':' << layout.has_msvdd_uv << ':' << layout.msvdd_uv;
        if (id.kind == AdvancedKind::clock_domain) out << ':' << observed_mode;
        return out.str();
    }
    static std::string rail_binding(uint32_t rail, uint32_t field, int32_t type, double base) {
        uint64_t bits = 0; static_assert(sizeof(bits) == sizeof(base), "double width"); std::memcpy(&bits, &base, sizeof(bits));
        std::ostringstream out; out.imbue(std::locale::classic()); out << "rail:" << rail << ':' << field << ':' << type << ':' << std::hex << bits; return out.str();
    }
    ActionResult execute_policy(const Command& cmd) {
        ActionResult result{}; if (!power_api() || !cmd.power_policy || *cmd.power_policy >= 32) { result.message = "Power policy interface or selection unavailable"; return result; }
        if (api_.lock(gpu_) != DC_OK) { result.message = "Could not lock GPU"; return result; }
        struct Unlock { CoreApi& api; dc_gpu* gpu; ~Unlock() { api.unlock(gpu); } } unlock{api_, gpu_};
        PowerSnapshot before; std::string why;
        if (!power_capture(before, why)) { result.message = "Power policy capture failed; no write issued: " + why; return result; }
        if (cmd.expected_power_state && *cmd.expected_power_state != power_state_token(before)) { result.message = "Power requests or pins changed during profile application; no write issued"; return result; }
        auto it = std::find_if(before.rows.begin(), before.rows.end(), [&](const dc_policy_row& r) { return r.policy == *cmd.power_policy; });
        if (it == before.rows.end() || it->board || !it->consistent || !(it->writable || it->named_current) || (it->unit != 0 && it->unit != 1)) { result.message = "Selected policy is unavailable or not writable"; return result; }
        if (!binding_matches(cmd, policy_binding(*it))) { result.message = "Policy binding changed; review the request before applying"; return result; }
        const double raw = cmd.operation == Command::Operation::stock ? static_cast<double>(it->default_value) : cmd.value * 1000.0;
        if (!std::isfinite(raw) || std::abs(raw - std::nearbyint(raw)) > 0.000001 || raw < it->minimum || raw > it->maximum) { result.message = "Policy request is outside its current range or precision"; return result; }
        const int64_t target = static_cast<int64_t>(std::nearbyint(raw)); result.requested = target / 1000.0;
        const auto old_pin = std::find(before.pin_ids.begin(), before.pin_ids.end(), *cmd.power_policy);
        const bool stock = cmd.operation == Command::Operation::stock;
        // The core's Stock also sends the board request again, so that the driver derives the policy anew.
        const bool hand_back = stock && api_.policy_stock;
        if (!hand_back && it->requested == target && ((stock && old_pin == before.pin_ids.end()) || (!stock && old_pin != before.pin_ids.end() && before.pin_values[static_cast<size_t>(old_pin - before.pin_ids.begin())] == target))) { result.ok = true; result.readback = target / 1000.0; result.message = "Policy request and pin already match"; return result; }
        before_history("power-policy",[this]{return history_power();},!stock);
        // A derived named current is not restorable, so Undo leaves the edited request until a board
        // request derives it again. A pinned one stays selected, and Undo refuses its derived value.
        Undo saved{}; saved.control = ControlId::power; saved.power = before;
        if (!derived_named(*it) || old_pin != before.pin_ids.end()) saved.power.selected_policy = *cmd.power_policy;
        remember(saved);
        if (stock && !hand_back && old_pin != before.pin_ids.end()) {
            const size_t pos = static_cast<size_t>(old_pin - before.pin_ids.begin());
            auto ids = before.pin_ids; auto values = before.pin_values; ids.erase(ids.begin() + pos); values.erase(values.begin() + pos);
            if (api_.pins_set(gpu_, ids.data(), values.data(), static_cast<uint32_t>(ids.size())) != DC_OK) { result.message = "Could not remove selected policy pin; Undo retained"; return result; }
            result.may_have_changed = true;
        }
        std::string message; bool wrote = false;
        if (hand_back) {
            auto statics = power_statics(); const auto name = std::to_string(*cmd.power_policy);
            std::vector<char> text(4096); size_t needed = 0; int32_t ok = 0;
            const auto status = api_.policy_stock(gpu_, &statics, *cmd.power_policy, 1, name.data(), name.size(), &ok, text.data(), text.size(), &needed);
            wrote = status == DC_OK && ok; text.back() = 0;
            message = status == DC_OK ? std::string(text.data()) : "Stock did not finish; the policy's default may already be written";
        } else { dc_policy_row desired = *it; desired.requested = target; wrote = set_policy(desired, message, !stock); }
        result.may_have_changed = true;
        PowerSnapshot after;
        if (!power_capture(after, why) || !power_geometry(before, after)) { result.message = "Policy readback or geometry unavailable; Undo retained"; return result; }
        auto selected = std::find_if(after.rows.begin(), after.rows.end(), [&](const dc_policy_row& r) { return r.policy == *cmd.power_policy; });
        result.readback = selected->requested / 1000.0;
        bool pins_same = true;
        for (size_t i = 0; i < before.pin_ids.size(); ++i) if (before.pin_ids[i] != *cmd.power_policy) { auto p = std::find(after.pin_ids.begin(), after.pin_ids.end(), before.pin_ids[i]); if (p == after.pin_ids.end() || after.pin_values[static_cast<size_t>(p - after.pin_ids.begin())] != before.pin_values[i]) pins_same = false; }
        for (auto id : after.pin_ids) if (id != *cmd.power_policy && std::find(before.pin_ids.begin(), before.pin_ids.end(), id) == before.pin_ids.end()) pins_same = false;
        auto selected_pin = std::find(after.pin_ids.begin(), after.pin_ids.end(), *cmd.power_policy);
        if (stock ? selected_pin != after.pin_ids.end() : (selected_pin == after.pin_ids.end() || after.pin_values[static_cast<size_t>(selected_pin - after.pin_ids.begin())] != target)) pins_same = false;
        bool peers_changed = after.board != before.board;
        for (size_t i = 0; i < before.rows.size(); ++i) if (before.rows[i].policy != *cmd.power_policy && before.rows[i].requested != after.rows[i].requested) peers_changed = true;
        const bool settled = hand_back || selected->requested == target;
        if (hand_back) result.requested = result.readback;
        result.ok = wrote && settled && pins_same;
        result.message = message.empty() ? (result.ok ? "Policy request applied" : "Policy request failed") : message;
        if (!settled) result.message += "; selected request readback differs";
        if (!pins_same) result.message += "; policy pins changed; Undo retained";
        if (peers_changed) result.message += "; coupled requests also changed; Undo can restore the captured state";
        return result;
    }
    ActionResult execute_power(const Command& cmd, bool undoing) {
        ActionResult result{};
        const bool legacy_nominal = pre_pascal_architecture();
        if (!power_capture_api() && !(legacy_nominal && nominal_power_api())) {
            result.message = "Power control read interfaces unavailable"; return result;
        }
        if (api_.lock(gpu_) != DC_OK) { result.message = "Could not lock GPU"; return result; }
        struct Unlock { CoreApi& api; dc_gpu* gpu; ~Unlock() { api.unlock(gpu); } } unlock{api_, gpu_};
        dc_cl_statics st{};
        std::optional<BoardPowerBounds> bounds;
        if (!undoing) {
            st = power_statics();
            bounds = legacy_nominal ? read_nominal_nvml_bounds() : read_board_power_bounds(st);
        }
        PowerSnapshot current; std::string why;
        auto failure = PowerCaptureFailure::other;
        const bool captured = power_capture(current, why, !undoing || undo_.back().power.nominal_only.has_value(), &failure);
        if (captured) clear_power_capture_error();
        else if (failure == PowerCaptureFailure::transient_table || failure == PowerCaptureFailure::transient_nominal)
            set_power_capture_error(why, true);
        if (undoing) {
            const PowerSnapshot saved = undo_.back().power;
            if (!captured || !power_geometry(saved, current)) { result.message = "Power Undo refused: " + (captured ? std::string("policy geometry changed") : why); return result; }
            if (!saved.nominal_only && !power_api()) { result.message = "Power Undo requires the full policy write interfaces"; return result; }
            if (saved.nominal_only) {
                if (!current.nominal_only->contains(saved.board)) { result.message = "Saved board request is outside the current NVML range"; return result; }
                bool ok = true;
                if (current.board != saved.board) {
                    result.may_have_changed = true;
                    ok = set_nominal_board(saved.board, *current.nominal_only, result.message);
                }
                PowerSnapshot final;
                result.ok = ok && power_capture(final, why, true) && power_geometry(saved, final) && final.board == saved.board;
                if (result.ok) {
                    undo_.pop_back();
                    result.readback = saved.board / 1000.0;
                    result.message = "Nominal NVML board power request restored and verified";
                } else result.message = "Nominal NVML board restoration unverified. Undo retained. " + result.message;
                return result;
            }
            if (saved.guard_unselected_pins && !same_unselected_pins(saved, current)) { result.message = "Power Undo refused: an unselected policy pin changed; current pins preserved"; return result; }
            const auto needs_write = [&](const dc_policy_row& row, const dc_policy_row& live) {
                return !row.board && row.requested != live.requested &&
                       (pinned_policy(saved, row.policy) || selected_policy(saved, row.policy));
            };
            const auto can_restore = [](const dc_policy_row& row, const dc_policy_row& live) {
                return (live.writable || live.named_current) && live.consistent &&
                       row.requested >= live.minimum && row.requested <= live.maximum;
            };
            if (current.board != saved.board) {
                st = power_statics();
                bounds = read_board_power_bounds(st);
                if (!bounds || !bounds->contains(saved.board)) {
                    result.message = "Power Undo refused: saved board request is outside the current writable range or bounds are unavailable";
                    return result;
                }
            } else {
                // A board write can change current requests and bounds. Without one, reject an
                // unrestorable request before suppressing the pins owned by the current edit.
                for (size_t i = 0; i < saved.rows.size(); ++i) {
                    if (needs_write(saved.rows[i], current.rows[i]) && !can_restore(saved.rows[i], current.rows[i])) {
                        result.message = "Power Undo refused: selected policy no longer restorable in fresh bounds; current pins preserved";
                        return result;
                    }
                }
            }
            if (api_.pins_set(gpu_, nullptr, nullptr, 0) != DC_OK) { result.message = "Could not suppress policy pins; no power write issued"; return result; }
            bool ok = true; std::string message;
            if (current.board != saved.board) { result.may_have_changed = true; if (!set_board(saved.board, message)) ok = false; }
            for (const auto& row : saved.rows) {
                PowerSnapshot fresh; if (!power_capture(fresh, why) || !power_geometry(saved, fresh)) { ok = false; message += "; policy geometry or readback changed"; break; }
                const auto it = std::find_if(fresh.rows.begin(), fresh.rows.end(), [&](const dc_policy_row& r) { return r.policy == row.policy; });
                if (!needs_write(row, *it)) continue;
                if (!can_restore(row, *it)) { ok = false; message += "; selected policy no longer restorable in fresh bounds"; continue; }
                result.may_have_changed = true; std::string note; if (!set_policy(row, note)) { ok = false; message += "; " + note; }
            }
            PowerSnapshot final; bool verified = power_capture(final, why) && power_geometry(saved, final);
            std::vector<uint32_t> verified_ids; std::vector<int64_t> verified_values;
            if (verified) {
                if (final.board != saved.board) ok = false;
                for (size_t i = 0; i < saved.rows.size(); ++i) { const auto& row = saved.rows[i]; const bool pinned = std::find(saved.pin_ids.begin(), saved.pin_ids.end(), row.policy) != saved.pin_ids.end(); const bool selected = (saved.selected_policy && *saved.selected_policy == row.policy) || std::find(saved.selected_policies.begin(), saved.selected_policies.end(), row.policy) != saved.selected_policies.end(); if (!row.board && (pinned || selected) && row.requested != final.rows[i].requested) ok = false; }
                for (size_t i = 0; i < saved.pin_ids.size(); ++i) for (size_t j = 0; j < saved.rows.size(); ++j) if (saved.rows[j].policy == saved.pin_ids[i] && final.rows[j].requested == saved.rows[j].requested) { verified_ids.push_back(saved.pin_ids[i]); verified_values.push_back(saved.pin_values[i]); }
                if (api_.pins_set(gpu_, verified_ids.data(), verified_values.data(), static_cast<uint32_t>(verified_ids.size())) != DC_OK || verified_ids.size() != saved.pin_ids.size()) ok = false;
                if (saved.guard_unselected_pins) {
                    PowerSnapshot restored; PowerSnapshot expected_pins = saved;
                    expected_pins.selected_policy.reset(); expected_pins.selected_policies.clear();
                    if (!power_capture(restored, why) || !same_unselected_pins(expected_pins, restored)) ok = false;
                }
            } else ok = false;
            result.ok = ok; result.message = ok ? "Board power and captured explicit policy requests restored; unpinned peers left to the driver" : "Power restoration incomplete or unverified; Undo retained" + message;
            if (ok && current.board == saved.board) {
                // Without a board request nothing derives an earlier driver-derived current again.
                std::vector<uint32_t> left;
                for (size_t i = 0; i < saved.rows.size(); ++i) if (derived_named(saved.rows[i]) && !pinned_policy(saved, saved.rows[i].policy) && !selected_policy(saved, saved.rows[i].policy) && final.rows[i].requested != saved.rows[i].requested) left.push_back(saved.rows[i].policy);
                if (!left.empty()) result.message += "; " + policy_names(left) + " not restored: " + (left.size() == 1 ? "its earlier value was" : "their earlier values were") + " derived by the driver from the board request";
            }
            if (ok) undo_.pop_back(); return result;
        }
        const bool stock = cmd.operation == Command::Operation::stock;
        if (captured && current.nominal_only) bounds = current.nominal_only;
        if (legacy_nominal && !captured) { result.message = "NVML board capture failed; no write issued: " + why; return result; }
        if (!captured && (!stock || failure == PowerCaptureFailure::unsupported_nominal)) { result.message = "Power capture failed; no write issued: " + why; return result; }
        if ((!captured || !current.nominal_only) && !power_api()) { result.message = "Full power policy write interfaces unavailable; no write issued"; return result; }
        if (cmd.expected_power_state && (!captured || *cmd.expected_power_state != power_state_token(current))) { result.message = "Power requests or pins changed during profile application; no write issued"; return result; }
        if (cmd.expected_binding && (!captured || !binding_matches(cmd, board_binding(current)))) { result.message = "Board policy geometry changed; no write issued"; return result; }
        if (!bounds) { result.message = "Power bounds or XOC state unavailable. No write issued."; return result; }
        uint32_t mw = 0;
        if (stock) {
            if (st.pl_def_state != DC_CL_STATIC_VALUE || !bounds->contains(st.pl_def_mw)) {
                result.message = "Stock power limit is unavailable within the current request range. No write issued.";
                return result;
            }
            mw = static_cast<uint32_t>(st.pl_def_mw);
        } else {
            const auto request = board_power_mw(cmd.value);
            if (!request) { result.message = "Power request must be a positive whole number of milliwatts in the supported numeric range."; return result; }
            mw = *request;
        }
        result.requested = mw / 1000.0;
        if (captured && current.board == mw) {
            // An extended request can leave a driver-derived current request above that policy's
            // own maximum. Named currents stay as derived. For an unnamed one the core is asked to
            // return it to its maximum, without sending the board request again; no Undo entry.
            const auto nominal = !current.nominal_only && current_above_maximum(current) ? read_board_power_bounds(st, nullptr, PowerRange::nominal) : std::nullopt;
            if (!nominal || nominal->contains(mw)) { result.ok = true; result.readback = result.requested; result.message = "Board request already matches"; return result; }
            dc_gpu_identity before_recheck{}; if (!identity(before_recheck)) { result.message = "GPU identity changed or unreadable; no write issued"; return result; }
            std::string note; const bool rechecked = recheck_board(mw, note);
            result.may_have_changed = true;
            st = power_statics();
            const auto got = read_board_request(st);
            result.ok = rechecked && (!got || *got == mw);
            // With XOC off the core refuses the request itself once it cannot confirm that the board
            // still holds it. That refusal asks for XOC, which is not what failed here.
            if (!rechecked && note.rfind("power request already configured", 0) != 0) note = "Current policies not checked: the configured board request could not be confirmed" + (note.empty() ? std::string() : " (" + note + ")");
            result.message = note.empty() ? "Board request already matches" : note;
            if (got) { result.readback = *got / 1000.0; if (*got != mw) result.message += "; readback differs from request"; }
            else result.message += "; follow-up configured read unavailable";
            return result;
        }
        if (!bounds->contains(mw)) {
            result.message = "Power request is outside the current range (" + bounds->description() + "). No write issued.";
            return result;
        }
        dc_gpu_identity before_write{}; if (!identity(before_write)) { result.message = "GPU identity changed or unreadable; no write issued"; return result; }
        before_history("power",[this]{return history_power();},!stock);
        if (captured) { Undo prior{}; prior.control = ControlId::power; prior.power = current; remember(prior); }
        std::string note;
        const bool set_ok = current.nominal_only ? set_nominal_board(mw, *current.nominal_only, note) : set_board(mw, note);
        result.may_have_changed = true;
        dc_gpu_identity id{};
        if (!identity(id)) { result.message = note + "; adapter identity unreadable after board write"; return result; }
        st = power_statics();
        const auto got = legacy_nominal && current.nominal_only ? read_nvml_board_request() : read_board_request(st);
        // dc_pl_set reports success only after exact readback on its write route.
        // An unreadable follow-up supplies no new sample for the display.
        result.ok = set_ok && (!got || *got == mw);
        if (current.nominal_only) {
            PowerSnapshot final;
            result.ok = result.ok && got && power_capture(final, why, true) && power_geometry(current, final) && final.board == mw;
            if (!result.ok) note += ". Nominal board request verification failed. Undo retained";
        }
        if (bounds->xoc && !stock && result.ok && got && *got == mw) {
            verified_xoc_request_mw_ = mw;
            if (last_.inspected_xoc_max_w) {
                last_.inspected_xoc_max_w = bounds->high_mw / 1000.0;
                last_.inspected_xoc_note = xoc_power_range_note(*bounds);
            }
        }
        result.message = note.empty() ? (result.ok ? "Board power applied" : "Board power write failed") : note;
        if (got) {
            result.readback = *got / 1000.0;
            if (*got != mw) result.message += "; readback differs from request";
        } else {
            result.message += "; follow-up configured read unavailable";
        }
        if (!captured) result.message += "; prior policy state unavailable, so this stock action cannot be undone";
        return result;
    }

    static bool advanced_equal(const AdvancedId& a, const AdvancedId& b) { return a.kind == b.kind && a.domain == b.domain; }
    static bool layout_equal(const dc_clkdom_layout& a, const dc_clkdom_layout& b) {
        return a.version == b.version && a.block_size == b.block_size && a.header == b.header && a.stride == b.stride && a.mask_dword == b.mask_dword && a.mode == b.mode && a.freq_khz == b.freq_khz && a.has_nvvdd_uv == b.has_nvvdd_uv && a.nvvdd_uv == b.nvvdd_uv && a.has_msvdd_uv == b.has_msvdd_uv && a.msvdd_uv == b.msvdd_uv;
    }
    bool advanced_capture(AdvancedId which, Undo& capture, std::string& why, std::string* read_only = nullptr) {
        if ((which.kind != AdvancedKind::clock_domain && which.kind != AdvancedKind::nvvdd && which.kind != AdvancedKind::msvdd) || which.domain >= DC_CLKDOM_SLOTS || !api_.clkdom_ok || !api_.clkdom_layout || !api_.clkdom_domains || !api_.clkdom_ok(gpu_)) { why = "Clock control capability unavailable"; return false; }
        dc_clkdom_layout layout{}; layout.size = sizeof(layout);
        if (retry(api_.clkdom_layout, gpu_, &layout) != DC_OK) { why = "Clock control layout unavailable"; return false; }
        uint32_t domains[DC_CLKDOM_SLOTS]{}; size_t count = 0;
        if (retry(api_.clkdom_domains, gpu_, domains, static_cast<size_t>(DC_CLKDOM_SLOTS), &count) != DC_OK || count > DC_CLKDOM_SLOTS || std::find(domains, domains + count, which.domain) == domains + count) { why = "Selected control is unavailable"; return false; }
        int64_t raw = 0;
        int32_t observed_mode = 0;
        if (which.kind == AdvancedKind::clock_domain) {
            if (!api_.clkdom_requests || !api_.clkdom_controls || !api_.clkdom_offered) { why = "Clock offset interface unavailable"; return false; }
            uint32_t controls[DC_CLKDOM_SLOTS]{}; size_t n = 0;
            if (retry(api_.clkdom_controls, gpu_, controls, static_cast<size_t>(DC_CLKDOM_SLOTS), &n) != DC_OK || n > DC_CLKDOM_SLOTS || std::find(controls, controls + n, which.domain) == controls + n || !api_.clkdom_offered(gpu_, which.domain)) { why = "Clock offset is not offered"; return false; }
            dc_clkdom_requests requests{}; requests.size = sizeof(requests);
            if (retry(api_.clkdom_requests, gpu_, &requests) != DC_OK || requests.count > DC_CLKDOM_SLOTS) { why = "Clock offset request unreadable"; return false; }
            auto row = std::find_if(requests.rows, requests.rows + requests.count, [&](const dc_clkdom_request& r) { return r.domain == which.domain; });
            if (row == requests.rows + requests.count || std::count_if(requests.rows, requests.rows + requests.count, [&](const dc_clkdom_request& r) { return r.domain == which.domain; }) != 1) { why = "Clock offset request is absent or ambiguous"; return false; }
            std::string restriction;
            if (row->freq_khz % 1000) restriction = "The current request cannot be restored in whole MHz";
            else if (!api_.clkdom_set) restriction = "Clock offset setter unavailable";
            else if (api_.clkdom_write_capability) {
                dc_outcome capability{};
                if (api_.clkdom_write_capability(gpu_, which.domain, row->mode, &capability) != DC_OK)
                    restriction = "Clock offset write capability unreadable";
                else if (capability.ok != 1)
                    restriction = capability.message[0] && std::memchr(capability.message, 0, sizeof(capability.message))
                        ? capability.message : "Clock offset adjustment unavailable";
            }
            // Cores predating the optional query retain their existing offered
            // controls and setter-side revalidation on each adjustment.
            if (!restriction.empty() && !read_only) { why = restriction; return false; }
            if (read_only) *read_only = std::move(restriction);
            raw = row->freq_khz;
            observed_mode = row->mode;
        } else {
            if (!api_.rail_cap || !api_.rail_set) { why = "Rail offset interface unavailable"; return false; }
            const int64_t rail = which.kind == AdvancedKind::nvvdd ? 0 : 1; dc_rail_offset_capability cap{}; cap.size = sizeof(cap);
            if (retry(api_.rail_cap, gpu_, rail, 1, static_cast<int64_t>(which.domain), &cap) != DC_OK || !cap.available || !cap.has_domain || cap.domain != which.domain || !cap.has_value) { why = "Selected rail request capability unavailable"; return false; }
            double mv = cap.value_mv; if (!std::isfinite(mv) || mv * 1000 < INT32_MIN || mv * 1000 > INT32_MAX || std::abs(mv * 1000 - std::nearbyint(mv * 1000)) > 0.000001) { why = "Rail request unreadable or not exactly restorable"; return false; }
            raw = static_cast<int64_t>(std::nearbyint(mv * 1000));
        }
        capture = {}; capture.control = ControlId::count; capture.advanced_entry = true; capture.advanced = which; capture.advanced_layout = layout; capture.value = static_cast<int32_t>(raw); capture.clock_mode = observed_mode; return true;
    }
    OffsetCheck& offset_record(uint32_t domain, const std::string& binding) {
        auto& record = offset_checks_[domain];
        if (record.binding != binding) record = {binding};
        return record;
    }
    ClockCheck clock_qualification(const Undo& capture, const OffsetCheck& record, std::string* groups = nullptr) {
        if (!api_.clkdom_write_capability || !api_.lock || !api_.unlock || !api_.telemetry || !opened_.uuid[0])
            return ClockCheck::unavailable;
        if (record.verified) return ClockCheck::verified;
        if (record.test_attempted || !api_.clkdom_known_pattern) return ClockCheck::candidate;
        dc_outcome pattern{};
        uint32_t mask = 0;
        if (api_.clkdom_known_pattern(gpu_, capture.advanced.domain, capture.clock_mode, &mask, &pattern) != DC_OK ||
            pattern.ok != 1 || !mask)
            return ClockCheck::candidate;
        if (groups) {
            if (pattern.message[0] && std::memchr(pattern.message, 0, sizeof(pattern.message))) *groups = pattern.message;
            else for (unsigned domain = 0; domain < DC_PRIV_DOMAINS; ++domain) if (mask & (1u << domain)) {
                if (!groups->empty()) *groups += ", ";
                *groups += "private clock " + std::to_string(domain);
            }
        }
        return ClockCheck::known_pattern;
    }
    bool advanced_preflight(AdvancedId id, int32_t target, Undo& before, std::string& why, bool allow_stock_escape = false, bool restoring = false) {
        if (!advanced_capture(id, before, why)) return false;
        bool xoc = false; const bool known = current_xoc(xoc);
        // A profile stores every readable request. One that already holds writes nothing, so it needs no gate.
        const bool unchanged = target == before.value;
        if (id.kind == AdvancedKind::clock_domain) {
            if (!unchanged && !restoring && !(allow_stock_escape && target == 0)) {
                const auto binding = advanced_binding(id, before.advanced_layout, before.clock_mode);
                const auto qualification = clock_qualification(before, offset_record(id.domain, binding));
                if (qualification != ClockCheck::verified && qualification != ClockCheck::known_pattern) {
                    why = "Verify this clock offset at P0 on the selected GPU first"; return false;
                }
            }
            if (target % 1000) { why = "Clock offset must be whole MHz"; return false; }
            if (id.domain == 2 && (!known || !xoc) && !unchanged && !(allow_stock_escape && target == 0)) { why = "Additional memory offset requires XOC session mode"; return false; }
            return true;
        }
        if (id.kind == AdvancedKind::msvdd && allow_stock_escape && target == 0) return api_.msvdd_reset != nullptr;
        if (!known) { why = "XOC session state unreadable"; return false; }
        if (id.kind == AdvancedKind::msvdd && !xoc && !unchanged) { why = "MSVDD offset requires XOC session mode"; return false; }
        dc_request_envelopes env{}; env.size = sizeof(env);
        if (!api_.envelopes || api_.envelopes(&env) != DC_OK) { why = "Rail request envelope unavailable"; return false; }
        double floor_mv = xoc ? -500.0 : -100.0;
        double ceiling_mv = (xoc || id.kind == AdvancedKind::msvdd) ? env.rail_offset_xoc_max_mv : env.rail_offset_max_mv;
        if (!std::isfinite(ceiling_mv) || ceiling_mv < 0 || ceiling_mv * 1000.0 > INT32_MAX) { why = "Rail request envelope invalid"; return false; }
        double floor_uv = floor_mv * 1000.0, ceiling_uv = ceiling_mv * 1000.0;
        if (target < std::min(floor_uv, static_cast<double>(before.value)) || target > std::max(ceiling_uv, static_cast<double>(before.value)) || (!(allow_stock_escape && target == 0) && (before.value < std::min(floor_uv, static_cast<double>(target)) || before.value > std::max(ceiling_uv, static_cast<double>(target))))) { why = "Rail request or its Undo is outside the current envelope"; return false; }
        return true;
    }
    void read_advanced(bool details) {
        auto& rows = last_.advanced_controls;
        std::set<uint32_t> refreshed_clocks;
        auto refresh = [&](AdvancedId id, const std::string& label) {
            if (id.kind == AdvancedKind::clock_domain && !refreshed_clocks.insert(id.domain).second) return;
            auto it = std::find_if(rows.begin(), rows.end(), [&](const AdvancedControl& row) { return advanced_equal(row.id, id); });
            Undo capture{}; std::string why, read_only;
            if (!advanced_capture(id, capture, why, &read_only)) { if (it != rows.end()) { it->state.availability = Availability::transient; it->state.detail = why;
                if (it->clock_check == ClockCheck::known_pattern) {
                    it->clock_check = ClockCheck::unavailable; it->known_clocks.clear();
                    it->can_verify = it->state.writable = it->state.stock_writable = false;
                }
                bool xoc = false; if (current_xoc(xoc) && !xoc) { if (id.kind == AdvancedKind::clock_domain && id.domain == 2) it->state.writable = false; if (id.kind == AdvancedKind::msvdd) { it->state.writable = false; it->state.stock_writable = api_.msvdd_reset && api_.lock && api_.unlock; } }
            } return; }
            if (it == rows.end()) { rows.push_back({}); it = rows.end() - 1; it->id = id; it->label = label; }
            it->binding = advanced_binding(id, capture.advanced_layout, capture.clock_mode);
            auto& state = it->state; const bool previous_writable = state.writable, previous_stock = state.stock_writable; state.availability = Availability::available; state.current = capture.value / 1000.0; state.stock = 0; state.unit = id.kind == AdvancedKind::clock_domain ? "MHz" : "mV"; state.step = 0.001;
            // Blackwell takes whole MHz per domain. Older drivers run a request at the clock bin below it.
            if (uint32_t grid = 0; id.kind == AdvancedKind::clock_domain && !clock_step_khz_) {
                int32_t measured = 0;
                if (retry(api_.clock_step, gpu_, &grid, &measured) == DC_OK && grid) { clock_step_khz_ = grid; clock_step_measured_ = measured != 0; }
            }
            if (id.kind == AdvancedKind::clock_domain) state.step = clock_architecture_.value_or(10) >= 10 || !clock_step_khz_ ? 1.0 : std::max(1.0, std::round(clock_step_khz_ / 1000.0));
            state.writable = api_.lock && api_.unlock; state.stock_writable = state.writable; state.detail = id.kind == AdvancedKind::clock_domain ? "Requested offset; physical response may differ" : "Stored request; physical voltage response is unverified";
            if (id.kind == AdvancedKind::clock_domain && id.domain == 2) { bool xoc = false; if (!current_xoc(xoc)) { state.availability = Availability::transient; state.writable = previous_writable; state.stock_writable = previous_stock; state.detail = "XOC session state unreadable"; } else if (!xoc) { state.writable = false; state.stock_writable = true; state.detail = "Additional memory offset requires XOC session mode; Stock remains available"; } }
            if (id.kind == AdvancedKind::nvvdd && (!api_.envelopes || !api_.clkdom_flags)) { state.writable = false; state.stock_writable = false; state.detail = "Rail request envelope or XOC state unavailable"; }
            if (id.kind != AdvancedKind::clock_domain) { bool xoc = false; dc_request_envelopes env{}; env.size = sizeof(env);
                if (current_xoc(xoc) && api_.envelopes && api_.envelopes(&env) == DC_OK) { const double low = xoc || id.kind == AdvancedKind::msvdd ? -500.0 : -100.0; const double high = xoc || id.kind == AdvancedKind::msvdd ? env.rail_offset_xoc_max_mv : env.rail_offset_max_mv; if (std::isfinite(high) && high >= 0) { state.low = std::min(low, *state.current); state.high = std::max(high, *state.current); } }
            }
            if (id.kind == AdvancedKind::msvdd) { int32_t enabled = 0, xoc = 0; if (!api_.clkdom_flags || retry(api_.clkdom_flags, gpu_, &enabled, &xoc) != DC_OK) { state.availability = Availability::transient; state.writable = previous_writable; state.stock_writable = previous_stock; state.detail = "MSVDD opt-in state unreadable"; } else { state.writable = enabled != 0 && api_.lock && api_.unlock && api_.envelopes; state.stock_writable = api_.msvdd_reset && api_.lock && api_.unlock; state.detail = enabled ? "Experimental stored request; physical response unverified" : "Experimental MSVDD opt-in is disabled"; } }
            if (id.kind == AdvancedKind::clock_domain) {
                // These are Python frontend editing/typo ranges, not measured
                // hardware limits; setters still validate the actual request.
                const bool xoc = last_.xoc_known && last_.xoc_enabled;
                double lo = -300.0, hi = 300.0;
                const auto& core = last_.controls[index(ControlId::core)];
                const auto& memory = last_.controls[index(ControlId::memory)];
                if (id.domain == 2) {
                    double mem_lo = -1000.0, mem_hi = 3000.0;
                    if (memory.low && memory.high && std::isfinite(*memory.low) && std::isfinite(*memory.high) && *memory.low <= *memory.high) { mem_lo = std::trunc(*memory.low); mem_hi = std::trunc(*memory.high); }
                    if (!xoc) { lo = mem_lo; hi = mem_hi; }
                    else {
                        uint32_t clock = 0;
                        if ((last_.telemetry.present & DC_T_MEM_P0MAX) && last_.telemetry.mem_p0max) clock = last_.telemetry.mem_p0max;
                        else if (last_.telemetry.present & DC_T_MEM) clock = last_.telemetry.mem;
                        const double typo = std::max({std::abs(mem_hi), static_cast<double>(clock / 4), 1000.0});
                        lo = -typo; hi = typo;
                    }
                } else if (xoc) {
                    lo = -1000.0; hi = 1000.0;
                    if (core.low && core.high && std::isfinite(*core.low) && std::isfinite(*core.high) && *core.low <= *core.high) { lo = *core.low; hi = *core.high; }
                }
                state.low = std::min(lo, *state.current); state.high = std::max(hi, *state.current);
                state.detail += "; slider range is a software editing range, not a hardware limit";
            }
            if (!read_only.empty()) {
                state.writable = state.stock_writable = false;
                state.detail = read_only;
            }
            if (id.kind == AdvancedKind::clock_domain) {
                auto& record = offset_record(id.domain, it->binding);
                const auto recovery_domain = clock_test_recovery_domain();
                const bool pending = recovery_domain == id.domain;
                it->known_clocks.clear();
                it->clock_check = pending ? ClockCheck::recovery : !read_only.empty() ? ClockCheck::unavailable :
                    clock_qualification(capture, record, &it->known_clocks);
                const bool supported = it->clock_check != ClockCheck::unavailable && !pending;
                if (!supported && !pending && record.verified) record = {it->binding};
                it->tested_pattern = it->clock_check == ClockCheck::known_pattern ||
                    (supported && (record.verified || record.test_attempted) &&
                     clock_qualification(capture, OffsetCheck{}) == ClockCheck::known_pattern);
                it->observed_clocks = record.verified ? record.observed : std::string{};
                it->observed_private_domain = record.verified ? record.private_domain : std::nullopt;
                it->can_verify = supported && !recovery_domain && (id.domain != 2 ||
                    (last_.xoc_known && last_.xoc_enabled)) && state.availability == Availability::available;
                if (it->clock_check == ClockCheck::known_pattern) {
                    if (id.domain != 2 || state.writable)
                        state.detail = "Clock pattern matches " + it->known_clocks + ".";
                }
                else if (!record.message.empty() && (supported || pending)) state.detail = record.message;
                else if (pending) state.detail = "Restore the clock test before continuing.";
                else if (!supported && read_only.empty()) state.detail = "Clock verification interface unavailable";
                else if (supported && !record.verified) state.detail = id.domain == 2 && !it->can_verify ?
                    "Enable XOC to verify the memory offset at P0." : "Counter response has not been tested at P0.";
                if (*it->clock_check != ClockCheck::verified && *it->clock_check != ClockCheck::known_pattern) {
                    state.writable = false;
                    state.stock_writable = read_only.empty() && api_.lock && api_.unlock &&
                        !recovery_domain && capture.value != 0;
                }
                if (recovery_domain) state.writable = state.stock_writable = false;
            }
        };
        if (!details) return;
        { auto old = rows; for (const auto& row : old) refresh(row.id, row.label); }
        if (details && api_.clkdom_domains && api_.clkdom_controls && api_.clkdom_offered) {
            uint32_t controls[DC_CLKDOM_SLOTS]{}; size_t n = 0;
            if (retry(api_.clkdom_controls, gpu_, controls, static_cast<size_t>(DC_CLKDOM_SLOTS), &n) == DC_OK && n <= DC_CLKDOM_SLOTS) for (size_t i = 0; i < n; ++i) {
                if (controls[i] >= DC_CLKDOM_SLOTS || !api_.clkdom_offered(gpu_, controls[i])) continue;
                char label[128]{}; size_t needed = 0; if (!api_.clkdom_label || api_.clkdom_label(gpu_, controls[i], label, sizeof(label), &needed) != DC_OK || needed > sizeof(label) || !label[0]) std::memcpy(label, "Clock domain", sizeof("Clock domain"));
                refresh({AdvancedKind::clock_domain, controls[i]}, controls[i] == 2 ? "Additional memory offset" : label);
            }
        }
        if (details && api_.rail_cap) {
            dc_rail_offset_capability cap{}; cap.size = sizeof(cap);
            if (retry(api_.rail_cap, gpu_, int64_t{0}, 1, int64_t{0}, &cap) == DC_OK && cap.available && cap.has_domain && cap.domain == 0) refresh({AdvancedKind::nvvdd, 0}, "NVVDD offset");
            cap = {}; cap.size = sizeof(cap);
            if (retry(api_.rail_cap, gpu_, int64_t{1}, 0, int64_t{0}, &cap) == DC_OK && cap.available && cap.has_domain && cap.domain >= 0 && cap.domain < DC_CLKDOM_SLOTS) refresh({AdvancedKind::msvdd, static_cast<uint32_t>(cap.domain)}, "MSVDD offset");
        }
    }
    std::optional<uint32_t> clock_test_pstate() {
        dc_gpu_identity id{};
        dc_telemetry t{}; t.size = sizeof(t);
        if (!identity(id) || retry(api_.telemetry, gpu_, &t) != DC_OK || !(t.present & DC_T_PSTATE)) return {};
        return t.pstate;
    }
    ActionResult prepare_clock_test_p0(uint32_t domain, bool request_hold = false) {
        ActionResult result;
        const auto state = clock_test_pstate();
        if (!state) { result.message = "Cannot read the selected GPU's performance state"; return result; }
        if (*state == 0 && !request_hold) { result.ok = true; return result; }
        if (!api_.clock_test_wait) { result.message = "P0 wait interface unavailable"; return result; }
        try {
            if (!clock_test_hold_) {
                // A pending test restoration refuses the release controls too.
                const std::string retry_hint = clock_test_recovery_domain() ?
                    " Put a load on the selected GPU until it reaches P0, then retry." :
                    " Keep the selected GPU at P0 or release it and retry.";
                if ((i2c_session_ && i2c_session_->holds_clock()) || (frequency_ && frequency_->needs_cleanup()) ||
                    (tuning_ && tuning_->state().maintenance_needed())) {
                    result.message = "An existing hold is active." + retry_hint;
                    return result;
                }
                const auto f = frequency_ ? frequency_->read() : FrequencyLockData{};
                if (f.current) { result.message = "An existing frequency lock is active." + retry_hint; return result; }
                if (f.legacy_known && f.legacy_available) {
                    // Refuse a visible foreign V/F request even on adapters where
                    // the older driver doesn't implement the V/F status query.
                    dc_vf_lock_status vf{};
                    if (api_.tuning.vf_status &&
                        api_.tuning.vf_status(gpu_, 0, 0, &vf) == DC_OK && vf.locked) {
                        result.message = "An existing V/F hold is active." + retry_hint;
                        return result;
                    }
                    clock_test_hold_ = ClockTestHold{domain, true};
                    const auto held = frequency_->hold_legacy_p0();
                    last_.frequency = frequency_->data();
                    if (!frequency_->needs_cleanup()) clock_test_hold_.reset();
                    result.may_have_changed = held.may_have_changed;
                    if (!held.ok) { result.message = held.message; return result; }
                } else {
                    dc_vf_delta_snapshot snapshot{};
                    std::vector<dc_vf_point> points;
                    std::string why;
                    if (!tuning_ || !curve_table(snapshot, points, why)) {
                        result.message = "No temporary P0 hold available. Bring the selected GPU to P0 and retry. " + why;
                        return result;
                    }
                    // 950 mV is a software cap for unattended verification. Use
                    // an existing point and respect a lower reported ceiling.
                    constexpr double temporary_hold_cap_mv = 950.0;
                    const double cap = std::min(temporary_hold_cap_mv,
                        max_hold_ceiling_mv().value_or(temporary_hold_cap_mv));
                    double mv = 0;
                    for (const auto& point : points)
                        if (point.volt_mv > mv && point.volt_mv <= cap && point.freq_mhz > 0) mv = point.volt_mv;
                    if (mv == 0) { result.message = "No V/F point within the temporary P0 hold range. Bring the selected GPU to P0 and retry."; return result; }
                    clock_test_hold_ = ClockTestHold{domain, false};
                    const auto held = tuning_->hold(6, static_cast<uint32_t>(std::llround(mv * 1000)), false, 0, false);
                    last_.tuning = tuning_->state();
                    if (!last_.tuning.maintenance_needed()) clock_test_hold_.reset();
                    result.may_have_changed = held.may_have_changed;
                    if (!held.ok) { result.message = held.message; return result; }
                }
            }
            unsigned stable = 0;
            for (unsigned n = 0; n < 15; ++n) {
                const auto sample = clock_test_pstate();
                stable = sample == 0u ? stable + 1 : 0;
                if (stable == 3) { result.ok = true; return result; }
                if (n < 14) api_.clock_test_wait(150);
            }
            result.message = "The temporary hold did not establish steady P0. Bring the selected GPU to P0 and retry.";
        } catch (const std::exception& error) {
            result.may_have_changed |= clock_test_hold_.has_value();
            result.message = error.what();
        }
        return result;
    }
    ActionResult release_clock_test_hold() {
        if (!clock_test_hold_) { ActionResult result; result.ok = true; return result; }
        try {
            auto result = clock_test_hold_->legacy ? release_frequency() : release_hold();
            if (result.ok) clock_test_hold_.reset();
            return result;
        } catch (const std::exception& error) {
            ActionResult result;
            result.message = error.what();
            return result;
        }
    }
    ActionResult restore_clock_test() {
        const auto domain = clock_test_recovery_domain();
        ActionResult result; result.ok = true;
        if (!domain) return result;
        if (clock_test_pending_.active) {
            auto check = restore_clock_effect(clock_test_api(), gpu_, clock_test_pending_);
            if (check.p0_lost) {
                result = prepare_clock_test_p0(*domain, true);
                if (result.ok) check = restore_clock_effect(clock_test_api(), gpu_, clock_test_pending_);
                else check.message += ". " + result.message;
            }
            result.ok = check.restored;
            result.may_have_changed |= check.attempted;
            result.message = check.message;
        }
        if (!clock_test_pending_.active) {
            const auto released = release_clock_test_hold();
            result.ok &= released.ok;
            result.may_have_changed |= released.may_have_changed;
            if (!released.message.empty()) {
                if (!result.message.empty()) result.message += ". ";
                result.message += released.message;
            }
        }
        if (auto found = offset_checks_.find(*domain); found != offset_checks_.end()) {
            found->second.verified = false;
            found->second.message = result.message;
        }
        return result;
    }
    ActionResult verify_clock_offset(const Command& cmd, bool* can_continue = nullptr) {
        ActionResult result;
        if (!cmd.advanced || cmd.advanced->kind != AdvancedKind::clock_domain) {
            result.message = "Select a clock offset to verify"; return result;
        }
        const auto id = *cmd.advanced;
        dc_gpu_identity selected{}; Undo before{}; std::string reason;
        if (!identity(selected) || !advanced_capture(id, before, reason)) {
            result.message = "Clock verification preflight failed. " + reason; return result;
        }
        const auto binding = advanced_binding(id, before.advanced_layout, before.clock_mode);
        if (!binding_matches(cmd, binding)) { result.message = "Clock offset binding changed. Refresh and verify again."; return result; }
        bool xoc = false;
        if (id.domain == 2 && (!current_xoc(xoc) || !xoc)) { result.message = "Enable XOC before testing the additional memory offset."; return result; }
        auto& before_test = offset_record(id.domain, binding);
        const bool previously_attempted = before_test.test_attempted;
        before_test = {binding};
        before_test.test_attempted = previously_attempted;
        const auto run = [&](bool acquire_hold) {
            auto ready = prepare_clock_test_p0(id.domain, acquire_hold);
            result.may_have_changed |= ready.may_have_changed;
            ClockEffectResult check;
            if (!ready.ok) { check.message = ready.message; return check; }
            Undo fresh{};
            if (!identity(selected) || !advanced_capture(id, fresh, reason) || fresh.value != before.value ||
                advanced_binding(id, fresh.advanced_layout, fresh.clock_mode) != binding ||
                (id.domain == 2 && (!current_xoc(xoc) || !xoc))) {
                check.message = "The selected clock request, binding or XOC state changed during P0 preparation.";
                return check;
            }
            return verify_clock_effect(clock_test_api(), gpu_, opened_.slot, opened_.uuid, id.domain, clock_test_pending_);
        };
        auto check = run(false);
        if (check.p0_lost && !check.attempted && !clock_test_hold_) check = run(true);
        result.may_have_changed |= check.attempted;
        Undo after{};
        bool complete = false;
        if (check.completed && check.restored && !clock_test_pending_.active) {
            if (identity(selected) && offset_checks_.count(id.domain) && advanced_capture(id, after, reason) &&
                before.value == after.value && binding == advanced_binding(id, after.advanced_layout, after.clock_mode)) {
                complete = true;
                offset_checks_.at(id.domain).verified = check.verified;
            }
            else check.message = "Clock verification ended with a changed or unreadable request or binding.";
        }
        if (clock_test_pending_.active && check.p0_lost) {
            const auto recovered = restore_clock_test();
            result.may_have_changed |= recovered.may_have_changed;
            check.message += ". " + recovered.message;
        } else if (!clock_test_pending_.active && clock_test_hold_) {
            const auto released = release_clock_test_hold();
            result.may_have_changed |= released.may_have_changed;
            check.message += ". " + released.message;
            if (!released.ok) complete = false;
        }
        if (can_continue) *can_continue = complete;
        const auto record = offset_checks_.find(id.domain);
        if (record != offset_checks_.end()) {
            record->second.test_attempted |= check.attempted;
            record->second.message = check.message;
            if (!complete) record->second.verified = false;
            if (record->second.verified) for (const auto& group : check.physical_groups) {
                if (!record->second.observed.empty()) record->second.observed += ", ";
                record->second.observed += group;
            }
            if (record->second.verified && check.coupled) record->second.observed += " (coupled)";
            if (record->second.verified && check.opposite) record->second.observed += " (opposite direction)";
            if (record->second.verified && !check.coupled) {
                for (uint32_t domain = 0; domain < DC_PRIV_DOMAINS; ++domain) {
                    const auto key = "private." + std::to_string(domain) + ".B";
                    if (std::any_of(check.changes.begin(), check.changes.end(), [&](const ClockEffectChange& change) {
                        return change.counter == key && change.independent && change.reversible;
                    })) { record->second.private_domain = domain; break; }
                }
            }
        }
        result.ok = record != offset_checks_.end() && record->second.verified;
        result.message = check.message;
        if (clock_test_recovery_domain()) {
            for (auto& row : last_.advanced_controls) if (row.id.kind == AdvancedKind::clock_domain) {
                row.can_verify = row.state.writable = row.state.stock_writable = false;
                if (row.id.domain == id.domain) {
                    row.clock_check = ClockCheck::recovery; row.state.detail = result.message;
                }
            }
        }
        return result;
    }
    ActionResult verify_all_clock_offsets() {
        ActionResult result;
        dc_gpu_identity selected{};
        if (!identity(selected)) { result.message = "Selected GPU identity unavailable"; return result; }
        read_advanced(true);
        std::map<uint32_t, std::string> candidates;
        bool skipped_memory = false;
        for (const auto& row : last_.advanced_controls) {
            if (row.clock_check != ClockCheck::candidate) continue;
            if (row.can_verify) candidates.emplace(row.id.domain, row.binding);
            else if (row.id.domain == 2 && !last_.xoc_enabled) skipped_memory = true;
        }
        size_t verified = 0;
        for (const auto& [domain, binding] : candidates) {
            if (clock_checks_cancelled_ && clock_checks_cancelled_()) {
                result.message = "Clock verification stopped before offset " + std::to_string(domain) + ". "; break;
            }
            Command command;
            command.operation = Command::Operation::verify_clock_offset;
            command.advanced = AdvancedId{AdvancedKind::clock_domain, domain};
            command.expected_binding = binding;
            bool can_continue = false;
            const auto checked = verify_clock_offset(command, &can_continue);
            result.steps.push_back({"Offset " + std::to_string(domain), checked.ok, checked.message});
            result.may_have_changed |= checked.may_have_changed;
            if (checked.ok) ++verified;
            if (!can_continue) {
                result.message = "Stopped at offset " + std::to_string(domain) + ". " + checked.message + " "; break;
            }
        }
        result.ok = result.message.empty() && verified > 0;
        result.message += "Verified " + std::to_string(verified) + " of " + std::to_string(result.steps.size()) + " clock offsets checked.";
        if (skipped_memory) result.message += " Enable XOC to include the memory offset.";
        return result;
    }
    ActionResult advanced_action(const Command& cmd, bool undoing) {
        ActionResult result{}; AdvancedId id = undoing ? undo_.back().advanced : *cmd.advanced;
        if (!api_.lock || !api_.unlock || api_.lock(gpu_) != DC_OK) { result.message = "Could not lock GPU for offset action"; return result; }
        struct Unlock { CoreApi& api; dc_gpu* gpu; ~Unlock() { api.unlock(gpu); } } unlock{api_, gpu_};
        dc_gpu_identity identity_now{}; Undo before{}; std::string why;
        if (!identity(identity_now) || !advanced_capture(id, before, why)) { result.message = "Offset capture failed; no write issued: " + why; return result; }
        if (!undoing && !binding_matches(cmd, advanced_binding(id, before.advanced_layout, before.clock_mode))) { result.message = "Offset binding changed; review the request before applying"; return result; }
        if (undoing && (!layout_equal(before.advanced_layout, undo_.back().advanced_layout) || before.clock_mode != undo_.back().clock_mode)) { result.message = "Offset layout or mode changed; Undo retained"; return result; }
        if(!undoing&&catalog_memory_guard_&&id.kind==AdvancedKind::clock_domain&&id.domain==2&&cmd.expected_request_raw&&before.value!=*cmd.expected_request_raw){result.message="Additional memory request changed before catalog dispatch; no write issued";return result;}
        if(undoing&&undo_.back().attempted_memory&&before.value!=undo_.back().value&&before.value!=*undo_.back().attempted_memory){result.message="Selected additional memory request changed outside the catalog attempt; Undo retained";return result;}
        double value = undoing ? undo_.back().value / 1000.0 : (cmd.operation == Command::Operation::stock ? 0.0 : cmd.value);
        const double raw = value * 1000.0;
        if (!std::isfinite(raw) || raw < INT32_MIN || raw > INT32_MAX || std::abs(raw - std::nearbyint(raw)) > 0.000001 || (id.kind == AdvancedKind::clock_domain && std::trunc(value) != value)) { result.message = "Offset is not exactly representable; no write issued"; return result; }
        Undo preflight{}; const bool stock = !undoing && cmd.operation == Command::Operation::stock;
        const bool strict = advanced_preflight(id, static_cast<int32_t>(std::nearbyint(raw)), preflight, why, false, undoing);
        if (!strict && (!stock || !advanced_preflight(id, static_cast<int32_t>(std::nearbyint(raw)), preflight, why, true))) { result.message = "Offset preflight failed; no write issued: " + why; return result; }
        if (!layout_equal(before.advanced_layout, preflight.advanced_layout) || before.value != preflight.value) { result.message = "Offset changed during preflight; no write issued"; return result; }
        result.requested = value;
        if (before.value == std::nearbyint(raw)) { result.ok = true; result.readback = value; result.message = "Offset already matches"; if (undoing) undo_.pop_back(); return result; }
        if(!undoing)before_history("advanced-offset",[this,id]{return history_advanced(id);},!stock);
        const bool undo_allowed = !stock || strict;
        if(!undoing&&catalog_memory_guard_&&id.kind==AdvancedKind::clock_domain&&id.domain==2)before.attempted_memory=static_cast<int32_t>(std::nearbyint(raw));
        if (!undoing && undo_allowed) remember(before);
        dc_outcome out{}; dc_status status;
        if (id.kind == AdvancedKind::clock_domain) status = api_.clkdom_set(gpu_, id.domain, value, &out);
        else if (id.kind == AdvancedKind::msvdd && !undoing && cmd.operation == Command::Operation::stock && api_.msvdd_reset) status = api_.msvdd_reset(gpu_, id.domain, &out);
        else status = api_.rail_set(gpu_, value, id.domain, id.kind == AdvancedKind::nvvdd ? 0 : 1, &out);
        result.may_have_changed = true; Undo after{};
        if (!identity(identity_now) || !advanced_capture(id, after, why) || !layout_equal(before.advanced_layout, after.advanced_layout)) { result.message = "Offset readback or geometry unavailable; Undo retained"; return result; }
        result.readback = after.value / 1000.0; result.ok = status == DC_OK && out.ok && after.value == std::nearbyint(raw);
        result.message = out.message[0] ? out.message : (result.ok ? "Offset applied" : "Offset write failed"); if (after.value != std::nearbyint(raw)) result.message += "; request readback differs";
        if (!undo_allowed) result.message += "; prior request cannot be undone under the current session bounds";
        if (undoing && result.ok) undo_.pop_back(); return result;
    }

    void refresh_rail_writer_evidence() {
        dc_rails_writer_evidence evidence{};
        evidence.size = sizeof(evidence);
        if (api_.rails.writer_evidence && api_.rails.writer_evidence(gpu_, &evidence) == DC_OK &&
            evidence.size == sizeof(evidence)) {
            std::copy(std::begin(evidence.state), std::end(evidence.state), last_.rail_writer_evidence.begin());
        }
    }

    void read_rails(std::optional<double>* nvvdd_effective_mv) {
        if (!rail_service_) return;
        refresh_rail_writer_evidence();
        auto rows = rail_service_->read(nvvdd_effective_mv); dc_rails_hold_record hold{}; hold.size = sizeof(hold);
        bool hold_known = false;
        if (api_.rails.hold) for (int i = 0; i < 2 && !hold_known; ++i) hold_known = api_.rails.hold(gpu_, &hold) == DC_OK && (!hold.present || (hold.rail >= 0 && hold.rail < static_cast<int>(DC_RAILS_COUNT)));
        const bool writer_available = api_.rails.set_raw && api_.rails.lock && api_.rails.unlock && api_.rails.identity && api_.rails.limits && api_.rails.fields && api_.rails.hold;
        bool any_writable = false; bool rail_established[DC_RAILS_COUNT]{};
        std::vector<RailControl> updated;
        for (uint32_t rail = 0; rail < DC_RAILS_COUNT; ++rail) for (uint32_t field = 0; field < DC_RAILS_LIMIT_FIELDS; ++field) {
            const auto& f = rows[rail].fields[field]; if (!f.established || !f.requested_uv || !rows[rail].type) continue;
            RailControl c{}; c.id = {rail, field}; if (f.estimated_base_mv) c.binding = rail_binding(rail, field, *rows[rail].type, *f.estimated_base_mv); c.state.availability = f.stale ? Availability::transient : Availability::available; c.state.current = *f.requested_uv / 1000.0; c.state.unit = "mV"; c.state.step = 0.001;
            if (f.initial_uv) c.state.stock = *f.initial_uv / 1000.0; c.estimated_base_mv = f.estimated_base_mv;
            if (f.estimated_base_mv && last_.xoc_known) {
                c.state.low = std::min(DC_RAILS_LIMIT_MIN_MV - *f.estimated_base_mv, *c.state.current);
                c.state.high = std::max((last_.xoc_enabled ? DC_RAILS_LIMIT_XOC_MAX_MV : DC_RAILS_LIMIT_MAX_MV) - *f.estimated_base_mv, *c.state.current);
            }
            const bool held = hold_known && hold.present && hold.rail == static_cast<int>(rail);
            const bool no_match = last_.rail_writer_evidence[rail] == DC_RAILS_WRITER_NO_MATCH;
            c.request_available = !no_match && writer_available && hold_known && !held && !f.stale;
            rail_established[rail] = true;
            if (!no_match && hold_known && writer_available && !held) any_writable = true;
            c.state.writable = !no_match && rail_mode_ && writer_available && hold_known && !held;
            c.state.stock_writable = !no_match && api_.rails.reset && f.initial_uv && hold_known && !held;
            c.state.detail = f.stale ? "Last request retained; fresh read unavailable" : held ? "A hold owns this rail" : "Stored request; initial value is captured, base voltage is estimated";
            if (no_match)
                c.state.detail += "; last attempt found no matching writer; reopen the adapter to retry detection";
            c.state.detail += "; slider bounds are software request limits, not measured voltage limits";
            if (!no_match && (f.stale || !hold_known)) { auto old = std::find_if(last_.rail_controls.begin(), last_.rail_controls.end(), [&](const RailControl& p) { return p.id.rail == rail && p.id.field == field; }); if (old != last_.rail_controls.end()) { c.state.writable = rail_mode_ && !held && old->state.writable; c.state.stock_writable = !held && old->state.stock_writable; } }
            updated.push_back(std::move(c));
        }
        last_.rail_controls = std::move(updated);
        last_.nvvdd_ceiling.reset();
        if (hold_known && rows[0].type) {
            const auto own = hold.present ? std::optional<HeadroomRaise>(headroom_raise(hold)) : std::nullopt;
            const auto marker = tuning_ ? tuning_->state().marker : HeadroomMarkerStatus{};
            VoltageCeiling ceiling; ceiling.mv = DC_RAILS_LIMIT_XOC_MAX_MV; bool complete = true;
            for (uint32_t field = 0; field < 3; ++field) {
                const auto& f = rows[0].fields[field];
                if (!f.established || f.stale || !f.requested_uv || !f.estimated_base_mv) { complete = false; break; }
                auto uv = std::int64_t{*f.requested_uv};
                if (own) uv = own->without(0, field, uv);
                if (const auto* raise = marker.outside()) uv = raise->without(0, field, uv);
                ceiling.requested_uv[field] = uv;
                ceiling.mv = std::min(ceiling.mv, *f.estimated_base_mv + uv / 1000.0 + (field == 0 ? rows[0].boost_mv : 0.0));
            }
            if (complete) last_.nvvdd_ceiling = ceiling;
        }
        dc_rails_caches cache{};
        cache.size = sizeof(cache);
        if (api_.voltage_evidence.caches && api_.voltage_evidence.caches(gpu_, &cache) == DC_OK)
            last_.rail_getter_cache = cache;
        else
            last_.rail_getter_cache.reset();
        if (!writer_available) { last_.rail_writable_known = true; last_.rail_writable = false; }
        else if (hold_known && any_writable) { last_.rail_writable_known = true; last_.rail_writable = true; }
        else if (hold_known) {
            bool all_established = true; for (bool established : rail_established) all_established = all_established && established;
            last_.rail_writable_known = all_established; last_.rail_writable = false;
        }

    }
    // A rail Undo entry still describes the card: the same rail type and a fresh
    // request equal to the captured one, for its field and a linked partner.
    static bool rail_undo_current(const RailUndo& u, const std::array<RailRow, DC_RAILS_COUNT>& rows) {
        if (u.rail < 0 || u.rail >= static_cast<int>(rows.size()) || u.field >= DC_RAILS_LIMIT_FIELDS || (u.partner_field && *u.partner_field >= DC_RAILS_LIMIT_FIELDS)) return false;
        const auto& row = rows[u.rail];
        const auto same = [&](uint32_t field, int32_t requested) { const auto& f = row.fields[field]; return !f.stale && f.requested_uv && *f.requested_uv == requested; };
        return row.type && *row.type == u.type && same(u.field, u.requested_uv) && (!u.partner_field || same(*u.partner_field, u.partner_requested_uv));
    }
    static bool exact_rail_uv(double mv, int32_t& out) {
        const double raw = mv * 1000.0;
        if (!std::isfinite(raw) || raw < INT32_MIN || raw > INT32_MAX || std::abs(raw - std::nearbyint(raw)) > 0.000001) return false;
        out = static_cast<int32_t>(std::nearbyint(raw)); return true;
    }
    ActionResult rail_action(const Command& cmd, bool undoing) {
        ActionResult result{}; if (!rail_service_) { result.message = "Rail controls unavailable"; return result; }
        if (!undoing && (!cmd.rail || cmd.rail->rail >= DC_RAILS_COUNT || cmd.rail->field >= DC_RAILS_LIMIT_FIELDS)) { result.message = "Invalid rail or field"; return result; }
        refresh_rail_writer_evidence();
        if (!undoing && last_.rail_writer_evidence[cmd.rail->rail] == DC_RAILS_WRITER_NO_MATCH) {
            result.message = "No matching writer for this rail on the last attempt. Reopen the adapter to retry detection.";
            return result;
        }
        // Python apply_vlim with Link ticked: both fields of one rail in one setter call.
        const RailPartnerRequest* partner = !undoing && cmd.rail_partner ? &*cmd.rail_partner : nullptr;
        // Python VLIM_LINKED: only reliability and alt-reliability are ever named together.
        if (partner && (cmd.operation != Command::Operation::apply || partner->id.rail != cmd.rail->rail || !rail_linked_pair(cmd.rail->field, partner->id.field))) { result.message = "Invalid linked rail field; no write issued"; return result; }
        bool xoc = false; if ((undoing || cmd.operation != Command::Operation::stock) && !effective_xoc(xoc)) { result.message = "XOC session state unreadable; no rail write issued"; return result; }
        if (!api_.rails.lock || !api_.rails.unlock || api_.rails.lock(gpu_) != DC_OK) { result.message = "Could not lock GPU for rail action"; return result; }
        struct UnlockRail { RailApi& api; dc_gpu* gpu; ~UnlockRail() { api.unlock(gpu); } } unlock{api_.rails, gpu_};
        const bool bound = !undoing && cmd.expected_binding && !cmd.expected_binding->empty();
        auto binding_now = [&](const RailId& id) -> std::optional<std::string> {
            auto rows = rail_service_->read(); const auto& row = rows[id.rail]; const auto& field = row.fields[id.field];
            if (!row.type || !field.established || field.stale || !field.estimated_base_mv) return std::nullopt;
            return rail_binding(id.rail, id.field, *row.type, *field.estimated_base_mv);
        };
        const auto partner_matches = [&] {
            if (!partner || partner->expected_binding.empty()) return true;
            const auto current = binding_now(partner->id); return current && *current == partner->expected_binding;
        };
        if (bound) { auto current = binding_now(*cmd.rail); if (!current || !binding_matches(cmd, *current)) { result.message = "Rail binding changed or unavailable; review the request before applying"; return result; } }
        if (!partner_matches()) { result.message = "Linked rail binding changed or unavailable; no write issued to either field"; return result; }
        struct BindingChanged {};
        RailResult action; bool recorded = false;
        auto capture = [&](const RailUndo& before) {
            if(!undoing)before_history("rail-limit",[this,&before]{std::vector<ScopedKey> keys{ScopedKey::rail_field(static_cast<uint32_t>(before.rail),before.field)};if(before.partner_field)keys.push_back(ScopedKey::rail_field(static_cast<uint32_t>(before.rail),*before.partner_field));return capture_scoped_profile(scoped_capture(),keys);},cmd.operation!=Command::Operation::stock);
            if (bound) { auto current = binding_now(*cmd.rail); if (!current || !binding_matches(cmd, *current)) throw BindingChanged{}; }
            if (!partner_matches()) throw BindingChanged{};
            if (cmd.expected_request_raw && before.requested_uv != *cmd.expected_request_raw) throw BindingChanged{};
            if (partner && partner->expected_request_raw && before.partner_requested_uv != *partner->expected_request_raw)
                throw BindingChanged{};
            Undo saved{}; saved.control = ControlId::count; saved.rail_entry = true; saved.rail = before; remember(saved); recorded = !suppress_undo_;
        };
        try {
            if (undoing) action = rail_service_->restore(undo_.back().rail, rail_mode_, xoc);
            else if (cmd.operation == Command::Operation::stock) action = rail_service_->stock(static_cast<int>(cmd.rail->rail), cmd.rail->field, capture);
            else if (partner) {
                int32_t uv = 0, partner_uv = 0;
                if (!exact_rail_uv(cmd.value, uv) || !exact_rail_uv(partner->value, partner_uv)) { result.message = "Rail request is not exactly representable in microvolts"; return result; }
                action = rail_service_->apply_pair(static_cast<int>(cmd.rail->rail), cmd.rail->field, uv, partner->id.field, partner_uv, rail_mode_, xoc, capture);
            }
            else { double raw = cmd.value * 1000.0; if (!std::isfinite(raw) || raw < INT32_MIN || raw > INT32_MAX || std::abs(raw - std::nearbyint(raw)) > 0.000001) { result.message = "Rail request is not exactly representable in microvolts"; return result; } action = rail_service_->apply(static_cast<int>(cmd.rail->rail), cmd.rail->field, static_cast<int32_t>(std::nearbyint(raw)), rail_mode_, xoc, capture); }
        } catch (const BindingChanged&) { result.message = "Rail binding or request changed during preflight; no write issued"; return result; }
        result.ok = action.ok; result.may_have_changed = action.may_have_changed; result.message = action.message;
        if (undoing) { if (action.ok) undo_.pop_back(); }
        else if (recorded) { if (!action.may_have_changed) undo_.pop_back(); else if (!rail_mode_) result.message += "; enable rail mode to use Undo"; }
        return result;
    }

    bool curve_table(dc_vf_delta_snapshot& snap, std::vector<dc_vf_point>& points, std::string& why, dc_vf_layout* captured_layout = nullptr) {
        if (!api_.curve_layout || !api_.curve || !api_.snapshot) { why = "Curve interfaces unavailable"; return false; }
        dc_vf_layout layout{}; layout.size = sizeof(layout); dc_vf_curve curve{}; curve.size = sizeof(curve);
        if (retry(api_.curve_layout, gpu_, 1, &layout) != DC_OK || !layout.n_entries || layout.n_entries > DC_VFP_POINTS || !layout.gpu_count || layout.gpu_count > layout.n_entries || layout.other_count > layout.n_entries || layout.freq_div == 0 || retry(api_.curve, gpu_, &curve) != DC_OK || curve.count != layout.gpu_count || !capture_curve(snap) || snap.count != layout.gpu_count || snap.freq_div != layout.freq_div) { why = "Complete V/F table unavailable"; return false; }
        for (uint32_t i = 0; i < layout.other_count; ++i) { if (layout.other_idx[i] >= layout.n_entries) { why = "Invalid trailing V/F geometry"; return false; } for (uint32_t j = 0; j < i; ++j) if (layout.other_idx[j] == layout.other_idx[i]) { why = "Duplicate trailing V/F geometry"; return false; } }
        for (uint32_t i = 0; i < layout.gpu_count; ++i) {
            const uint32_t idx = layout.gpu_idx[i]; bool point = false, delta = false;
            if (idx >= layout.n_entries || std::find(layout.other_idx, layout.other_idx + layout.other_count, idx) != layout.other_idx + layout.other_count) { why = "Invalid GPU V/F geometry"; return false; }
            for (uint32_t j = 0; j < i; ++j) if (layout.gpu_idx[j] == idx) { why = "Duplicate V/F geometry"; return false; }
            for (uint32_t j = 0; j < curve.count; ++j) if (curve.points[j].idx == idx) { if (point || !std::isfinite(curve.points[j].volt_mv) || !std::isfinite(curve.points[j].freq_mhz)) { why = "Invalid V/F point"; return false; } point = true; }
            for (uint32_t j = 0; j < snap.count; ++j) if (snap.deltas[j].idx == idx) delta = true;
            if (!point || !delta) { why = "Incomplete V/F point geometry"; return false; }
        }
        for (uint32_t i = 0; i < curve.count; ++i) { auto it = std::find_if(snap.deltas, snap.deltas + snap.count, [&](const dc_vf_delta& d) { return d.idx == curve.points[i].idx; }); if (it == snap.deltas + snap.count || it->delta_khz != curve.points[i].delta_khz) { why = "V/F reads disagree"; return false; } }
        points.assign(curve.points, curve.points + curve.count); if (captured_layout) *captured_layout = layout;
        return true;
    }
    bool pre_pascal_architecture() {
        uint32_t architecture = 0;
        if (api_.frequency.architecture && retry(api_.frequency.architecture, gpu_, &architecture) == DC_OK && architecture)
            clock_architecture_ = architecture;
        // NVIDIA describes Maxwell GPU Boost 2.0 as one clock offset, while
        // Pascal introduced separate offsets per voltage point. The older
        // route writes only the offset, even if a table getter answers.
        // https://www.nvidia.com/en-us/geforce/news/geforce-gtx-1080-gaming-perfected/
        // Unknown architecture still requires a complete curve capture.
        return clock_architecture_ && *clock_architecture_ >= 1 && *clock_architecture_ <= 3;
    }
    static bool same_curve_layout(const dc_vf_layout& a, const dc_vf_layout& b) {
        if (!a.n_entries || a.n_entries != b.n_entries || a.gpu_count != b.gpu_count || a.other_count != b.other_count || a.freq_div != b.freq_div) return false;
        return std::equal(a.gpu_idx, a.gpu_idx + a.gpu_count, b.gpu_idx) && std::equal(a.other_idx, a.other_idx + a.other_count, b.other_idx);
    }
    bool same_curve_geometry(const dc_vf_delta_snapshot& a, const dc_vf_delta_snapshot& b) {
        if (a.freq_div != b.freq_div || a.count != b.count) return false;
        for (uint32_t i = 0; i < a.count; ++i) if (std::find_if(b.deltas, b.deltas + b.count, [&](const dc_vf_delta& d) { return d.idx == a.deltas[i].idx; }) == b.deltas + b.count) return false;
        return true;
    }
    bool same_curve_mapping(const std::vector<dc_vf_point>& saved, const std::vector<dc_vf_point>& now, uint32_t div) {
        if (!div || saved.size() != now.size()) return false;
        // Evaluated curve frequencies include driver propagation and are not
        // the per-row base plus that row's boost-table request.
        for (const auto& p : saved) {
            auto it = std::find_if(now.begin(), now.end(), [&](const dc_vf_point& q) { return q.idx == p.idx; });
            if (it == now.end() || !std::isfinite(p.volt_mv) || !std::isfinite(p.freq_mhz) || !std::isfinite(it->volt_mv) || !std::isfinite(it->freq_mhz) || p.volt_mv <= 0 || p.freq_mhz <= 0 || it->freq_mhz <= 0 || p.volt_mv != it->volt_mv) return false;
        }
        return true;
    }
    ActionResult curve_action(const Command& cmd, bool undoing,bool preflight=false) {
        ActionResult result{}; const bool reset = cmd.operation == Command::Operation::reset_curve;
        if (!api_.lock || !api_.unlock || !api_.apply_deltas || (!undoing && reset && !api_.reset_curve) || (!undoing && !reset && !api_.envelopes)) { result.message = "V/F write interfaces unavailable"; return result; }
        if (api_.lock(gpu_) != DC_OK) { result.message = "Could not lock GPU for V/F write"; return result; }
        struct Unlock { CoreApi& api; dc_gpu* gpu; ~Unlock() { api.unlock(gpu); } } unlock{api_, gpu_};
        dc_gpu_identity id{}; dc_vf_delta_snapshot before{}; dc_vf_layout before_layout{}; std::vector<dc_vf_point> points; std::string why;
        if (!identity(id) || !curve_table(before, points, why, &before_layout)) { result.message = "V/F read failed or identity changed: " + why; return result; }
        dc_vf_delta_snapshot desired = before;
        if (undoing) {
            desired = undo_.back().curve;
            if (!same_curve_geometry(before, desired) || !same_curve_layout(undo_.back().curve_layout, before_layout) || !same_curve_mapping(undo_.back().curve_points, points, desired.freq_div)) { result.message = "V/F geometry changed; Undo retained"; return result; }
        } else {
            const auto baseline_changed = [&](const char* field) {
                result.message = std::string("V/F baseline changed (") + field + "); refresh the curve";
                return result;
            };
            if (cmd.expected_curve_freq_div != before.freq_div) return baseline_changed("frequency divisor");
            if (cmd.expected_curve.size() != points.size()) return baseline_changed("point count");
            if (cmd.expected_curve_layout && !same_curve_layout(*cmd.expected_curve_layout,before_layout))
                return baseline_changed("layout");
            if (!same_curve_mapping(cmd.expected_curve, points, before.freq_div))
                return baseline_changed("point mapping");
            for (const auto& point : points) {
                const auto it = std::find_if(cmd.expected_curve.begin(), cmd.expected_curve.end(), [&](const dc_vf_point& p) { return p.idx == point.idx; });
                // Evaluated MHz can move between reads without a change to the
                // point geometry or the requested boost-table delta.
                if (it == cmd.expected_curve.end() || std::count_if(cmd.expected_curve.begin(), cmd.expected_curve.end(), [&](const dc_vf_point& p) { return p.idx == point.idx; }) != 1)
                    return baseline_changed("point indices");
                if (it->delta_khz != point.delta_khz) return baseline_changed("requested delta");
            }
            if (reset) { if (!cmd.curve_deltas.empty()) { result.message = "Reset cannot include point edits"; return result; } for (uint32_t i = 0; i < desired.count; ++i) desired.deltas[i].delta_khz = 0; }
            else {
                dc_request_envelopes limits{}; limits.size = sizeof(limits);
                if (api_.envelopes(&limits) != DC_OK || limits.max_abs_delta_khz <= 0 || cmd.curve_deltas.empty() || cmd.curve_deltas.size() > desired.count) { result.message = "V/F request envelope or edits unavailable"; return result; }
                for (size_t i = 0; i < cmd.curve_deltas.size(); ++i) {
                    const auto& edit = cmd.curve_deltas[i]; auto it = std::find_if(desired.deltas, desired.deltas + desired.count, [&](const dc_vf_delta& d) { return d.idx == edit.idx; });
                    if (it == desired.deltas + desired.count || edit.delta_khz < -limits.max_abs_delta_khz || edit.delta_khz > limits.max_abs_delta_khz || std::count_if(cmd.curve_deltas.begin(), cmd.curve_deltas.end(), [&](const dc_vf_delta& d) { return d.idx == edit.idx; }) != 1) { result.message = "Invalid, duplicate, or out-of-range V/F point"; return result; }
                    it->delta_khz = edit.delta_khz;
                }
            }
        }
        if(preflight){result.ok=true;result.message="Fresh V/F target, complete baseline, geometry and request preflight passed";return result;}
        if (same_curve(before, desired)) { result.ok = true; result.message = "V/F curve already matches"; if (undoing) undo_.pop_back(); return result; }
        if (!undoing) before_history("vf-curve", [this]{ return history_curve(); }, false);
        if (!undoing) { Undo saved{}; saved.control = ControlId::count; saved.curve_entry = true; saved.curve = before; saved.curve_layout = before_layout; saved.curve_points = points; remember(saved); }
        const auto before_points = points; dc_outcome out{}; dc_status status;
        if (undoing) status = api_.apply_deltas(gpu_, desired.deltas, desired.count, &out);
        else if (reset) status = api_.reset_curve(gpu_, &out);
        else status = api_.apply_deltas(gpu_, cmd.curve_deltas.data(), cmd.curve_deltas.size(), &out);
        result.may_have_changed = true; dc_vf_delta_snapshot after{}; dc_vf_layout after_layout{}; points.clear();
        if (!identity(id) || !curve_table(after, points, why, &after_layout)) { result.message = "V/F readback unavailable; Undo retained"; return result; }
        result.ok = status == DC_OK && out.ok && same_curve(after, desired) && same_curve_layout(before_layout, after_layout) && same_curve_mapping(before_points, points, before.freq_div);
        result.message = out.message[0] ? out.message : (result.ok ? "V/F curve applied" : "V/F write failed");
        if (!same_curve(after, desired) || !same_curve_layout(before_layout, after_layout) || !same_curve_mapping(before_points, points, before.freq_div)) result.message += "; point readback or geometry differs; Undo retained";
        if (undoing && result.ok) undo_.pop_back(); return result;
    }

    // The driver takes whole clock bins and rounds to the nearest. A request may lose a bin but never
    // gain one, except at the lower end, where the lowest legal bin is used.
    static int64_t core_bin(double mhz, uint32_t grid_khz, int32_t low_mhz) {
        const double bins = std::max(std::floor(std::trunc(mhz) * 1000.0 / grid_khz), std::ceil(low_mhz * 1000.0 / grid_khz));
        return static_cast<int64_t>(std::ceil(bins * grid_khz / 1000.0));
    }
    struct ProfileItem { Command command; Undo undo; ProfileJson data; bool changed = false; };
    static bool keys_are(const ProfileJson& object, std::initializer_list<const char*> keys) {
        if (!object.is_object() || object.size() != keys.size()) return false;
        for (auto key : keys) if (!object.contains(key)) return false;
        return true;
    }
    bool profile_item(ControlId control, const ProfileJson* requested, ProfileItem& item, std::string& why) {
        item = {}; item.command.operation = Command::Operation::apply; item.command.control = control; item.undo.control = control;
        auto read_int = [](const ProfileJson& j) -> int64_t { if (!j.is_number_integer()) throw std::runtime_error("profile value must be an integer"); if (j.is_number_unsigned() && j.get<uint64_t>() > static_cast<uint64_t>(INT64_MAX)) throw std::runtime_error("profile integer is too large"); return j.get<int64_t>(); };
        if (control == ControlId::core || control == ControlId::memory) {
            bool memory = control == ControlId::memory; dc_offset_range r{}; dc_mem_offset_scale scale{}; scale.scale = 1;
            if (!api_.set_offset || !api_.range || retry(api_.range, gpu_, memory ? 2u : 0u, &r) != DC_OK || !r.present) { why = "offset range unavailable"; return false; }
            uint32_t step = 1, grid = 0; int32_t measured = 0;
            if (memory) { if (!api_.scale || !api_.step || retry(api_.scale, gpu_, &scale) != DC_OK || !scale.scale || !(step = api_.step(gpu_))) { why = "memory scale or step unavailable"; return false; } }
            else {
                if (!api_.clock_step || retry(api_.clock_step, gpu_, &grid, &measured) != DC_OK || !grid) { why = "core clock grid unavailable"; return false; }
                if (!pre_pascal_architecture()) {
                    item.undo.core_curve_captured = curve_table(item.undo.curve, item.undo.curve_points, why, &item.undo.curve_layout);
                    if (!item.undo.core_curve_captured) return false;
                }
            }
            item.undo.value = r.current; item.undo.scale = scale.scale;
            const std::string unit = memory ? std::string(scale.unit) : "MHz";
            int64_t desired = r.current;
            if (requested) {
                if (!(memory ? keys_are(*requested, {"value", "unit", "scale"}) : keys_are(*requested, {"value", "unit"})) || !(*requested)["unit"].is_string() || (*requested)["unit"].get<std::string>() != unit || (memory && read_int((*requested)["scale"]) != scale.scale)) throw std::runtime_error("offset unit or scale does not match current adapter");
                desired = read_int((*requested)["value"]);
            }
            if (requested && desired != r.current)
                desired = memory ? desired / static_cast<int64_t>(step) * static_cast<int64_t>(step) : core_bin(static_cast<double>(desired), grid, r.low);
            if (requested && desired != r.current && (desired < r.low || desired > r.high)) { why = "saved offset is outside the current range"; return false; }
            item.command.value = static_cast<double>(desired) / scale.scale; item.changed = desired != r.current;
            if(memory&&catalog_memory_guard_){item.undo.attempted_memory=static_cast<int32_t>(desired);item.command.expected_request_raw=r.current;}
            item.data = {{"value", desired}, {"unit", unit}}; if (memory) item.data["scale"] = scale.scale; return true;
        }
        if (control == ControlId::boost) {
            int32_t value = 0; if (!api_.boost || !api_.boost_set || retry(api_.boost, gpu_, &value) != DC_OK || value < 0 || value > 100) { why = "voltage boost unavailable"; return false; }
            int64_t desired = value; if (requested) { if (!keys_are(*requested, {"value", "unit"}) || (*requested)["unit"] != "%") throw std::runtime_error("invalid boost unit or fields"); desired = read_int((*requested)["value"]); }
            if (desired < 0 || desired > 100) { why = "boost out of range"; return false; }
            item.undo.value = value; item.command.value = static_cast<double>(desired); item.changed = desired != value; item.data = {{"value", desired}, {"unit", "%"}}; return true;
        }
        if (control == ControlId::fan) {
            dc_fan_capabilities caps{}; caps.size = sizeof(caps);
            if (!api_.fan_restore || !api_.fan_caps || !capture_fan(item.undo.fan) || retry(api_.fan_caps, gpu_, &caps) != DC_OK) { why = "fan requests unavailable"; return false; }
            bool all_auto = true, all_manual = true, uniform = true; int32_t value = item.undo.fan.fans[0].level;
            for (uint32_t i = 0; i < item.undo.fan.count; ++i) { const auto& f = item.undo.fan.fans[i]; all_auto = all_auto && !f.manual; all_manual = all_manual && f.manual; uniform = uniform && f.level == value; }
            bool automatic = all_auto; int64_t desired = value;
            if (requested) {
                if (!keys_are(*requested, {"mode", "value", "unit"}) || (*requested)["unit"] != "%" || !(*requested)["mode"].is_string()) throw std::runtime_error("invalid fan fields");
                auto mode = (*requested)["mode"].get<std::string>(); if (mode != "auto" && mode != "manual") throw std::runtime_error("invalid fan mode"); automatic = mode == "auto"; desired = read_int((*requested)["value"]);
                if (automatic && desired != 0) throw std::runtime_error("automatic fan value must be zero");
            } else if (!all_auto && !(all_manual && uniform)) { why = "mixed fan requests omitted"; return false; }
            if (automatic) { if (!caps.automatic || !api_.fan_reset) { why = "automatic fan control unavailable"; return false; } item.command.operation = Command::Operation::stock; item.changed = !all_auto; desired = 0; }
            else { if (!caps.manual || !api_.fan_set || desired < caps.min || desired > caps.max || desired > 100) { why = "manual fan request unavailable or out of range"; return false; } item.command.value = static_cast<double>(desired); item.changed = !(all_manual && uniform && value == desired); }
            item.data = {{"mode", automatic ? "auto" : "manual"}, {"value", desired}, {"unit", "%"}}; return true;
        }
        if (control == ControlId::power) {
            dc_cl_statics st = power_statics();
            if (!power_capture(item.undo.power, why, true)) return false;
            auto bounds = item.undo.power.nominal_only ? item.undo.power.nominal_only : read_board_power_bounds(st);
            if (!bounds) { why = "power bounds or XOC state unavailable"; return false; }
            int64_t desired = item.undo.power.board;
            if (requested) { if (!keys_are(*requested, {"value", "unit"}) || (*requested)["unit"] != "mW") throw std::runtime_error("invalid power unit or fields"); desired = read_int((*requested)["value"]); }
            if (desired != item.undo.power.board) {
                if (!bounds->contains(desired)) { why = "power request outside current writable bounds"; return false; }
                if (!bounds->contains(item.undo.power.board)) { why = "current board request is outside restorable bounds"; return false; }
            }
            item.command.value = desired / 1000.0;
            item.changed = desired != item.undo.power.board;
            item.data = {{"value", desired}, {"unit", "mW"}};
            return true;
        }
        why = "unknown control"; return false;
    }
    ProfileJson import_python_tuning(const ProfileJson& doc, const dc_gpu_identity& id) {
        if (!doc.is_object() || !doc.contains("scope") || !doc["scope"].is_string()) throw std::runtime_error("unsupported Python profile scope");
        if (doc["scope"] != "tuning_action") throw std::runtime_error("unsupported Python profile scope");
        if (!keys_are(doc, {"schema", "scope", "saved_at", "saved_ts", "device", "incomplete", "tuning_action"}) || !doc["schema"].is_number_integer() || doc["schema"] != 2 || !doc["saved_at"].is_string() || doc["saved_at"].get<std::string>().empty() || !doc["saved_ts"].is_number() || !std::isfinite(doc["saved_ts"].get<double>())) throw std::runtime_error("invalid Python tuning profile metadata");
        const auto& device = doc["device"];
        if (!keys_are(device, {"name", "vbios", "driver", "uuid", "slot"}) || !device["slot"].is_string() || device["slot"].get<std::string>().empty()) throw std::runtime_error("invalid Python tuning profile device metadata");
        for (auto it = device.begin(); it != device.end(); ++it) if (!it.value().is_null() && !it.value().is_string()) throw std::runtime_error("invalid Python tuning profile device metadata");
        if (device["slot"] != id.slot) throw std::runtime_error("Python tuning profile belongs to a different adapter slot");
        if (device["uuid"].is_string() && !device["uuid"].get<std::string>().empty() && device["uuid"] != id.uuid) throw std::runtime_error("Python tuning profile belongs to a different GPU UUID");
        if (!doc["incomplete"].is_array()) throw std::runtime_error("invalid completeness metadata");
        for (const auto& entry : doc["incomplete"]) if (!entry.is_string()) throw std::runtime_error("invalid completeness metadata");
        if (!doc["incomplete"].empty()) throw std::runtime_error("Python tuning profile is incomplete");
        const auto& action = doc["tuning_action"];
        if (!action.is_object() || !action.contains("kind") || !action["kind"].is_string()) throw std::runtime_error("invalid tuning action data");
        const std::string kind = action["kind"].get<std::string>();
        if (kind != "memory" && kind != "boost" && kind != "domain" && kind != "rail_offset") throw std::runtime_error("unsupported Python tuning action kind: " + kind);
        if (!(kind == "memory" ? keys_are(action, {"kind", "index", "value", "scale"}) : keys_are(action, {"kind", "index", "value"}))) throw std::runtime_error("invalid tuning action fields");
        if (kind == "domain") { if (!action["index"].is_number_integer() || action["index"].is_number_unsigned() && action["index"].get<uint64_t>() >= 32 || action["index"].get<int64_t>() < 0 || action["index"].get<int64_t>() >= 32) throw std::runtime_error("invalid clock control index"); }
        else if (!action["index"].is_null()) throw std::runtime_error("index is only valid for a clock domain");
        if (!action["value"].is_number_integer() || (action["value"].is_number_unsigned() && action["value"].get<uint64_t>() > INT32_MAX)) throw std::runtime_error("invalid tuning action value");
        const int64_t value = action["value"].get<int64_t>();
        if (value < INT32_MIN || value > INT32_MAX) throw std::runtime_error("invalid tuning action value");
        ProfileJson controls = ProfileJson::object(); ProfileJson advanced = ProfileJson::array();
        if (kind == "memory") {
            if (!action["scale"].is_number()) throw std::runtime_error("invalid memory scale");
            const double saved_scale = action["scale"].get<double>();
            if (!std::isfinite(saved_scale) || saved_scale <= 0 || saved_scale >= 2147483648.0 || (value / saved_scale) * saved_scale != value) throw std::runtime_error("invalid or nonrepresentable memory scale");
            dc_mem_offset_scale current{}; if (!api_.scale || retry(api_.scale, gpu_, &current) != DC_OK || !current.scale || !std::memchr(current.unit, 0, sizeof(current.unit))) throw std::runtime_error("current memory scale unavailable");
            controls["memory"] = {{"value", value}, {"unit", current.unit}, {"scale", current.scale}};
        } else if (kind == "boost") {
            if (value < 0 || value > 100) throw std::runtime_error("invalid voltage boost request");
            controls["boost"] = {{"value", value}, {"unit", "%"}};
        } else if (kind == "domain") {
            if (value % 1000) throw std::runtime_error("clock domain offset cannot be replayed exactly");
            advanced.push_back({{"kind", "clock_domain"}, {"domain", action["index"]}, {"value", value}, {"unit", "kHz"}});
        } else {
            advanced.push_back({{"kind", "nvvdd"}, {"domain", 0}, {"value", value}, {"unit", "uV"}});
        }
        ProfileJson translated = {{"format", "druta-native-daily"}, {"version", 1}, {"target", {{"uuid", id.uuid}, {"slot", id.slot}}}, {"controls", controls}};
        if (!advanced.empty()) { translated["version"] = 2; translated["advanced"] = advanced; } return translated;
    }
    dc_gpu_identity history_identity(){dc_gpu_identity id{};if(!identity(id)||!id.uuid[0])throw std::runtime_error("Fresh paired UUID required for disk Undo");return id;}
    ProfileJson history_daily(const std::vector<ControlId>& controls){const auto id=history_identity();ProfileJson doc={{"format","druta-native-daily"},{"version",1},{"target",{{"uuid",id.uuid},{"slot",id.slot}}},{"controls",ProfileJson::object()}};for(auto control:controls){ProfileItem item;std::string why;if(!profile_item(control,nullptr,item,why))throw std::runtime_error(why);const char* key=control==ControlId::memory?"memory":control==ControlId::boost?"boost":control==ControlId::fan?"fan":control==ControlId::power?"power":"core";doc["controls"][key]=item.data;}return doc;}
    ProfileJson history_advanced(AdvancedId which){const auto id=history_identity();Undo captured;std::string why;if(!advanced_capture(which,captured,why))throw std::runtime_error(why);const char* kind=which.kind==AdvancedKind::clock_domain?"clock_domain":which.kind==AdvancedKind::nvvdd?"nvvdd":"msvdd";return {{"format","druta-native-daily"},{"version",2},{"target",{{"uuid",id.uuid},{"slot",id.slot}}},{"controls",ProfileJson::object()},{"advanced",ProfileJson::array({{{"kind",kind},{"domain",which.domain},{"value",captured.value},{"unit",which.kind==AdvancedKind::clock_domain?"kHz":"uV"}}})}};}
    ProfileJson history_fan(){const auto id=history_identity();dc_fan_state current{};current.size=sizeof(current);if(retry(api_.fan_state,gpu_,&current)!=DC_OK)throw std::runtime_error("Requested fan policies unavailable for disk Undo");return capture_fan_profile(id,current);}
    ProfileJson history_curve(){const auto id=history_identity();auto data=std::make_unique<LiveData>();data->identity=id;data->connected=true;dc_vf_delta_snapshot snapshot{};std::string why;if(!curve_table(snapshot,data->curve,why,&data->curve_layout))throw std::runtime_error(why);dc_request_envelopes bounds{};bounds.size=sizeof(bounds);if(retry(api_.envelopes,&bounds)!=DC_OK||bounds.max_abs_delta_khz<=0)throw std::runtime_error("Curve envelope unavailable for disk Undo");data->curve_freq_div=snapshot.freq_div;data->curve_max_abs_delta_khz=bounds.max_abs_delta_khz;return capture_curve_profile(*data);}
    // Where NVML's nominal board limit is the only power control, that limit is the whole request.
    ProfileJson history_power(){const auto id=history_identity();auto snapshot=std::make_unique<PowerSnapshot>();std::string why;if(!power_capture(*snapshot,why,true))throw std::runtime_error(why);if(snapshot->nominal_only)return history_daily({ControlId::power});ProfileJson rows=ProfileJson::array(),pins=ProfileJson::object();for(const auto& row:python_power_rows(*snapshot)){ProfileJson unit=row.unit?ProfileJson(*row.unit):ProfileJson();rows.push_back({{"policy",row.policy},{"type",row.type},{"channel",row.channel},{"unit",unit},{"minimum",row.minimum},{"maximum",row.maximum},{"requested",row.requested},{"board",row.board},{"named_current",row.named_current},{"writable",row.writable},{"consistent",row.consistent}});}for(size_t i=0;i<snapshot->pin_ids.size();++i)pins[std::to_string(snapshot->pin_ids[i])]=snapshot->pin_values[i];ProfileJson doc={{"schema",2},{"scope","power_action"},{"saved_at","prewrite"},{"saved_ts",std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count()},{"device",{{"name",id.name},{"vbios",id.vbios},{"driver",id.driver},{"uuid",id.uuid},{"slot",id.slot}}},{"incomplete",ProfileJson::array()},{"power_action",{{"board_mw",snapshot->board},{"rows",rows},{"pins",pins}}}};(void)parse_python_power_profile(doc);return doc;}
    ProfileJson history_timing(const ProfileJson& document){if(!timings_)throw std::runtime_error("Timing service unavailable");const auto id=history_identity();const auto current=history_timing_pinned_?timings_->capture_pinned():timings_->capture();const auto normalized=normalize_timing_profile(document,id,current);auto fields=validate_timing_profile(normalized,id,current);for(auto& request:fields){const auto field=std::find_if(current.fields.begin(),current.fields.end(),[&](const auto& f){return f.name==request.field;});if(field==current.fields.end())throw std::runtime_error("Selected timing field unavailable");const auto word=std::find_if(current.broadcast.begin(),current.broadcast.end(),[&](const auto& w){return w.name==field->reg;});if(word==current.broadcast.end())throw std::runtime_error("Selected timing word unavailable");request.value=(word->value>>field->lo)&field->maximum;}return capture_timing_profile(id,current,fields);}
    ProfileJson history_components(const std::vector<ProfileComponent>& components){
        std::vector<ProfileComponent> saved;bool power=false;
        const auto add_power=[&]{if(!power){saved.push_back({"Coupled power before write",history_power()});power=true;}};
        for(const auto& component:components){const auto description=inspect_profile(component.document);if(!description.valid)throw std::runtime_error(description.error);const auto scope=description.scope;
            if(std::any_of(description.targets.begin(),description.targets.end(),[](const auto& t){return t=="power:*"||t=="power:board"||t.rfind("power:policy:",0)==0;}))add_power();
            if(scope==ProfileScope::python_power)continue;
            if(scope==ProfileScope::daily||scope==ProfileScope::python_tuning){const auto id=history_identity();const auto document=scope==ProfileScope::python_tuning?import_python_tuning(component.document,id):component.document;std::vector<ControlId> selected;for(const auto& pair:{std::pair<const char*,ControlId>{"memory",ControlId::memory},{"boost",ControlId::boost}})if(document["controls"].contains(pair.first))selected.push_back(pair.second);
                // Before Pascal the core offset is one request of its own, not an edit of the curve.
                const bool core=document["controls"].contains("core"),core_offset=core&&pre_pascal_architecture();if(core_offset)selected.push_back(ControlId::core);
                if(!selected.empty())saved.push_back({component.name,history_daily(selected)});if(document["controls"].contains("fan"))saved.push_back({"Fan policies before write",history_fan()});if(core&&!core_offset)saved.push_back({"Curve before core edit",history_curve()});if(document.contains("advanced"))for(const auto& entry:document["advanced"]){AdvancedId key;const auto kind=entry.at("kind").get<std::string>();key.kind=kind=="clock_domain"?AdvancedKind::clock_domain:kind=="nvvdd"?AdvancedKind::nvvdd:AdvancedKind::msvdd;key.domain=entry.at("domain").get<uint32_t>();saved.push_back({component.name,history_advanced(key)});}continue;}
            if(scope==ProfileScope::scoped||scope==ProfileScope::python_rails){auto snapshot=scoped_capture();const auto document=scope==ProfileScope::python_rails?import_python_rail_profile(component.document,snapshot):component.document;const auto plan=plan_scoped_profile(document,snapshot);std::vector<ScopedKey> keys;for(const auto& step:plan.steps)if(step.key.kind==ScopedKey::Kind::rail)keys.push_back(step.key);if(!keys.empty())saved.push_back({component.name,capture_scoped_profile(snapshot,keys)});continue;}
            if(scope==ProfileScope::curve){saved.push_back({component.name,history_curve()});continue;}
            if(scope==ProfileScope::fan){saved.push_back({component.name,history_fan()});continue;}
            if(scope==ProfileScope::timing||scope==ProfileScope::legacy_timing){saved.push_back({component.name,history_timing(component.document)});continue;}
            if(scope==ProfileScope::voltage_policy){const auto parsed=validate_voltage_policy_profile(component.document);saved.push_back({component.name,capture_voltage_policy_profile(voltage_policy_->read(parsed.request.selection),parsed.request.selection)});continue;}
            if(scope==ProfileScope::power_integral){const auto current=power_integral_->read();const auto requests=stage_power_integral_profile(component.document,current,false);std::vector<PowerIntegralKey> keys;for(const auto& r:requests)keys.push_back({r.policy,r.field});saved.push_back({component.name,capture_power_integral_profile(current,keys)});continue;}
            if(scope==ProfileScope::voltage_tables){const auto& current=voltage_tables_->read();const auto requests=stage_voltage_tables_profile(component.document,current);std::vector<VoltageTableKey> keys;for(const auto& r:requests)keys.push_back(r.key);if(!keys.empty()&&keys.front().family==VoltageTableFamily::offsets)saved.push_back({component.name,capture_voltage_offsets_profile(current,keys)});else saved.push_back({component.name,capture_voltage_tables_profile(current,keys)});continue;}
            if(scope==ProfileScope::voltage_limits){const auto& current=voltage_limits_->read();const auto requests=stage_voltage_limits_profile(component.document,current);std::vector<VoltageLimitKey> keys;for(const auto& r:requests)keys.push_back(r.key);saved.push_back({component.name,capture_voltage_limits_profile(current,keys)});continue;}
            if(scope==ProfileScope::power_saving){const auto& current=power_saving_->read();const auto requests=stage_power_saving_profile(component.document,current);std::vector<PowerSavingKey> keys;for(const auto& r:requests)keys.push_back(r.key);saved.push_back({component.name,capture_power_saving_profile(current,keys)});continue;}
            if(scope==ProfileScope::clock_gating){const auto& current=clock_gating_->read();const auto requests=stage_clock_gating_profile(component.document,current);std::vector<ClockGatingFamily> keys;for(const auto& r:requests)keys.push_back(r.family);saved.push_back({component.name,capture_clock_gating_profile(current,keys)});continue;}
            if(scope==ProfileScope::icx){Command read;read.operation=Command::Operation::i2c_read;const auto result=i2c_session_->execute(read);if(!result.ok)throw std::runtime_error(result.message);saved.push_back({component.name,capture_icx_preset(i2c_session_->data().controller)});continue;}
            if(description.targets==std::vector<std::string>{"annotation:power"})continue;
            throw std::runtime_error("Selected profile has no semantic reverse-capture adapter");
        }
        if(saved.empty())throw std::runtime_error("No selected requests captured for disk Undo");return saved.size()==1?saved.front().document:compose_profiles(saved);
    }
    ScopedSnapshot scoped_capture(PowerSnapshot* power_before = nullptr,
                                  std::array<RailRow, DC_RAILS_COUNT>* rails_before = nullptr) {
        dc_gpu_identity id{};
        if (!identity(id) || !id.uuid[0]) throw std::runtime_error("Fresh paired GPU identity unavailable");
        ScopedSnapshot snapshot; snapshot.target = {id.uuid, id.slot};
        bool xoc = false; const bool xoc_known = effective_xoc(xoc);
        dc_cl_statics power_st = power_statics();
        const auto bounds = power_bounds_api() && xoc_known ? read_board_power_bounds(power_st) : std::nullopt;
        PowerSnapshot power; std::string why;
        if (power_capture(power, why)) {
            if (power_before) *power_before = power;
            if (bounds) {
                ScopedCurrent row; row.key = ScopedKey::board_power(); row.binding = board_binding(power); row.unit = "mW";
                row.value = power.board; row.low = bounds->low_mw; row.high = bounds->high_mw; row.fresh = row.writable = true;
                snapshot.entries.push_back(std::move(row));
            }
            for (const auto& policy : power.rows) {
                if (policy.board || !policy.consistent || !(policy.writable || policy.named_current) || (policy.unit != 0 && policy.unit != 1)) continue;
                ScopedCurrent row; row.key = ScopedKey::policy_request(policy.policy); row.binding = policy_binding(policy);
                row.channel=policy.channel;row.policy_type=policy.type;
                row.unit = policy.unit == 0 ? "mW" : "mA"; row.value = policy.requested;
                row.low = policy.minimum; row.high = policy.maximum; row.fresh = row.writable = true;
                auto pin = std::find(power.pin_ids.begin(), power.pin_ids.end(), policy.policy);
                if (pin != power.pin_ids.end()) row.pin_value = power.pin_values[static_cast<size_t>(pin - power.pin_ids.begin())];
                snapshot.entries.push_back(std::move(row));
            }
        }
        if (rail_service_) {
            refresh_rail_writer_evidence();
            const auto rails = rail_service_->read(); if (rails_before) *rails_before = rails;
            dc_rails_hold_record hold{}; hold.size = sizeof(hold);
            const bool hold_known = retry(api_.rails.hold, gpu_, &hold) == DC_OK && (!hold.present || (hold.rail >= 0 && hold.rail < static_cast<int>(DC_RAILS_COUNT)));
            const bool writer = api_.rails.set_raw && api_.rails.lock && api_.rails.unlock && api_.rails.identity && api_.rails.limits && api_.rails.fields;
            for (uint32_t rail = 0; rail < DC_RAILS_COUNT; ++rail) for (uint32_t field = 0; field < DC_RAILS_LIMIT_FIELDS; ++field) {
                const auto& f = rails[rail].fields[field];
                if (!rails[rail].type || !f.established || !f.requested_uv || !f.estimated_base_mv || !xoc_known) continue;
                // Match Rails::set_limits: retain current requests above the
                // normal ceiling, and allow the current/captured initial floor.
                const double low = std::min({std::ceil((DC_RAILS_LIMIT_MIN_MV - *f.estimated_base_mv) * 1000.0), static_cast<double>(*f.requested_uv), static_cast<double>(f.initial_uv.value_or(*f.requested_uv))});
                const double high = std::max(std::floor(((xoc ? DC_RAILS_LIMIT_XOC_MAX_MV : DC_RAILS_LIMIT_MAX_MV) - *f.estimated_base_mv) * 1000.0), static_cast<double>(*f.requested_uv));
                if (!std::isfinite(low) || !std::isfinite(high) || low < INT32_MIN || high > INT32_MAX || low > high) continue;
                ScopedCurrent row; row.key = ScopedKey::rail_field(rail, field);
                row.binding = rail_binding(rail, field, *rails[rail].type, *f.estimated_base_mv); row.unit = "uV";
                row.value = *f.requested_uv; row.low = static_cast<int64_t>(low); row.high = static_cast<int64_t>(high);
                row.fresh = !f.stale; row.writable = last_.rail_writer_evidence[rail] != DC_RAILS_WRITER_NO_MATCH && rail_mode_ && writer && hold_known && (!hold.present || hold.rail != static_cast<int>(rail));
                snapshot.entries.push_back(std::move(row));
            }
        }
        // Individual unavailable families do not erase unrelated qualified rows.
        if (!identity(id)) throw std::runtime_error("GPU identity changed during profile capture");
        last_.scoped_profiles = std::make_shared<ScopedSnapshot>(snapshot);
        return snapshot;
    }
    ActionResult scoped_action(const Command& cmd,const ProfileJson* in_memory=nullptr,bool preflight=false,bool verify=false) {
        ActionResult result; bool aggregate_stored = false;
        if (!api_.lock || !api_.unlock || api_.lock(gpu_) != DC_OK) { result.message = "Could not lock GPU for profile capture"; return result; }
        struct Unlock { CoreApi& api; dc_gpu* gpu; ~Unlock() { api.unlock(gpu); } } unlock{api_, gpu_};
        try {
            PowerSnapshot power; std::array<RailRow, DC_RAILS_COUNT> rails{};
            const auto captured = scoped_capture(&power, &rails);
            if (cmd.operation == Command::Operation::prepare_scoped_profile) {
                result.ok = true; result.message = "Captured " + std::to_string(captured.entries.size()) + " understood rail/power requests for profile selection"; return result;
            }
            if (!in_memory && !cmd.scoped_profile) throw std::runtime_error("No explicit profile selection/document");
            if (cmd.operation == Command::Operation::save_scoped_profile) {
                if (cmd.profile_path.empty()) throw std::runtime_error("Choose a profile path");
                auto wanted = captured;
                if (const auto raise = outside_raise()) for (auto& row : wanted.entries)
                    if (row.key.kind == ScopedKey::Kind::rail) row.value = raise->without(row.key.rail, row.key.field, row.value);
                write_profile(cmd.profile_path, capture_scoped_profile(wanted, cmd.scoped_profile->selection));
                result.ok = true; result.message = "Selected configured rail/power requests saved; omitted controls are unchanged. Loading previews; Apply is explicit."; return result;
            }
            const auto& document=in_memory?*in_memory:cmd.scoped_profile->document;
            const auto plan = plan_scoped_profile(document, captured);
            if(verify){const auto mismatch=scoped_profile_readback_error(plan,captured);result.ok=mismatch.empty();result.message=mismatch.empty()?"Final selected scoped requests verified":mismatch;return result;}
            if(preflight){result.ok=true;result.message="Selected rail/power profile fresh preflight passed";return result;}
            if (std::none_of(plan.steps.begin(), plan.steps.end(), [](const auto& step) { return step.execute_required; })) {
                result.ok = true; result.message = "Selected requests already match"; return result;
            }
            if (hold_owned() && std::any_of(plan.steps.begin(), plan.steps.end(), [](const auto& step) { return step.execute_required && step.key.kind == ScopedKey::Kind::rail; }))
                throw std::runtime_error("Release the owned V/F hold before applying rail limits");
            // The expert pair uses the same single SET and linked Undo as the
            // main rail editor. The outer catalog verifies both fields again.
            if (cmd.expert && plan.steps.size() == 2 && plan.steps[0].key == ScopedKey::rail_field(0, 0) &&
                plan.steps[1].key == ScopedKey::rail_field(0, 1)) {
                auto linked = plan.steps[0].command;
                const auto& alt = plan.steps[1];
                linked.expected_request_raw = plan.steps[0].before;
                linked.rail_partner = RailPartnerRequest{*alt.command.rail, alt.command.value, alt.binding, alt.before};
                return execute(linked);
            }
            HistoryScope history(*this,"load-scoped",[this,&document]{return history_components({{"selected scope",document}});},true);
            before_history("load-scoped",[]{return ProfileJson();});
            Undo power_undo{}; power_undo.control = ControlId::power; power_undo.power = power;
            power_undo.power.guard_unselected_pins = true;
            for (const auto& step : plan.steps) if (step.key.kind == ScopedKey::Kind::policy) power_undo.power.selected_policies.push_back(step.key.policy);
            Undo aggregate{}; aggregate.control = ControlId::count; remember(aggregate); aggregate_stored = true;
            bool power_recorded = false;
            std::string expected_power = power_state_token(power);
            suppress_undo_ = true;
            struct Reset { bool& flag; ~Reset() { flag = false; } } reset{suppress_undo_};
            for (const auto& step : plan.steps) {
                if (!step.execute_required) continue;
                bool appended = false;
                if (step.key.kind == ScopedKey::Kind::rail) {
                    const auto& row = rails[step.key.rail]; const auto& field = row.fields[step.key.field];
                    Undo saved{}; saved.control = ControlId::count; saved.rail_entry = true;
                    saved.rail = {static_cast<int>(step.key.rail), step.key.field, *row.type, *field.requested_uv};
                    undo_.back().group.push_back(saved); appended = true;
                } else if (!power_recorded) { undo_.back().group.push_back(power_undo); power_recorded = true; appended = true; }
                // Existing writers re-read target, geometry, gate and range. Stop
                // on coupling-induced changes rather than rewriting bindings.
                auto command = step.command;
                if (step.key.kind == ScopedKey::Kind::rail) command.expected_request_raw = step.before;
                else command.expected_power_state = expected_power;
                const auto action = execute(command);
                if (!action.may_have_changed && appended) {
                    undo_.back().group.pop_back();
                    if (step.key.kind != ScopedKey::Kind::rail) power_recorded = false;
                }
                result.may_have_changed = result.may_have_changed || action.may_have_changed;
                if (!action.ok) throw std::runtime_error(action.message);
                if (step.key.kind != ScopedKey::Kind::rail) {
                    PowerSnapshot after; std::string why;
                    if (!power_capture(after, why)) throw std::runtime_error("Coupled power readback unavailable: " + why);
                    expected_power = power_state_token(after);
                }
            }
            const auto mismatch = scoped_profile_readback_error(plan, scoped_capture());
            if (!mismatch.empty()) throw std::runtime_error(mismatch);
            if (undo_.back().group.empty()) { undo_.pop_back(); aggregate_stored = false; }
            result.ok = true; result.message = "Selected rail/power requests and policy pins verified; grouped Undo retains captured requests";
        } catch (const std::exception& error) {
            if (aggregate_stored && undo_.back().group.empty()) { undo_.pop_back(); aggregate_stored = false; }
            result.may_have_changed = result.may_have_changed || aggregate_stored;
            result.message = std::string("Scoped profile failed: ") + error.what() + (aggregate_stored ? "; grouped Undo retained" : "; no writes issued");
        }
        return result;
    }

    ProfileJson capture_full_document(const Command& cmd,std::vector<std::pair<uint32_t,std::string>>* derived=nullptr) {
        if(!api_.lock||!api_.unlock||api_.lock(gpu_)!=DC_OK)throw std::runtime_error("Could not lock GPU for full capture");
        struct Unlock{CoreApi& api;dc_gpu* gpu;~Unlock(){api.unlock(gpu);}}unlock{api_,gpu_};
            auto id=std::make_unique<dc_gpu_identity>();if(!identity(*id))throw std::runtime_error("Fresh full-profile adapter identity unavailable");
            const auto bounded=[](const auto& value)->std::string{const auto* end=static_cast<const char*>(std::memchr(value,0,sizeof(value)));if(!end)throw std::runtime_error("Malformed full-profile identity string");return {value,end};};
            const auto now=std::chrono::system_clock::now();const auto seconds=std::chrono::system_clock::to_time_t(now);std::tm local{};localtime_s(&local,&seconds);char stamp[32]{};std::strftime(stamp,sizeof(stamp),"%Y-%m-%d %H:%M:%S",&local);
            ProfileJson doc={{"schema",2},{"saved_at",stamp},{"saved_ts",std::chrono::duration<double>(now.time_since_epoch()).count()},
                {"device",{{"name",bounded(id->name)},{"vbios",bounded(id->vbios)},{"driver",bounded(id->driver)},{"uuid",bounded(id->uuid)},{"slot",bounded(id->slot)},{"mem_type_id",nullptr}}},
                {"core_off_mhz",nullptr},{"mem_off_units",nullptr},{"mem_off_true_mhz",nullptr},{"mem_off_scale",nullptr},{"power_limit_mw",nullptr},{"current_limits_ma",ProfileJson::object()},
                {"volt_boost_pct",nullptr},{"fan_pct",nullptr},{"fan_manual",nullptr},{"fan_control_state",nullptr},{"vf_deltas",nullptr},{"vf_applicable",true},{"incomplete",ProfileJson::array()},
                {"rail_limits_mv",ProfileJson::object()},{"rail_limits_uv",ProfileJson::object()},{"nvvdd_offset_mv",nullptr},{"msvdd_offsets_mv",ProfileJson::object()},{"clock_domain_offsets_mhz",ProfileJson::object()},{"i2c",nullptr}};
            const auto missing=[&](const std::string& message){doc["incomplete"].push_back(message);};
            auto caps=std::make_unique<dc_capabilities>();caps->size=sizeof(*caps);const bool has_caps=retry(api_.capabilities,gpu_,caps.get())==DC_OK&&caps->size==sizeof(*caps);
            if(has_caps&&(caps->present&DC_C_MEM_TYPE_ID))doc["device"]["mem_type_id"]=caps->mem_type_id;
            for(const bool memory:{false,true}){dc_offset_range value{};const auto status=retry(api_.range,gpu_,memory?2u:0u,&value);if(status==DC_OK&&value.present){if(memory){doc["mem_off_units"]=value.current;dc_mem_offset_scale scale{};
                    if(retry(api_.scale,gpu_,&scale)==DC_OK&&scale.scale&&std::memchr(scale.unit,0,sizeof(scale.unit))){doc["mem_off_scale"]=scale.scale;doc["mem_off_true_mhz"]=double(value.current)/scale.scale;}else missing("Memory offset scale NOT captured");
                }else doc["core_off_mhz"]=value.current;}
                else if((has_caps&&(memory?caps->mem_off_range.present:caps->core_off_range.present))||status==DC_E_FAILED)missing(memory?"Memory offset NOT captured":"Core offset NOT captured");}
            uint32_t architecture=0;const bool known_arch=retry(api_.frequency.architecture,gpu_,&architecture)==DC_OK;const bool vf_applicable=!known_arch||architecture!=2;doc["vf_applicable"]=vf_applicable;
            if(vf_applicable){auto curve=std::make_unique<dc_vf_delta_snapshot>();std::vector<dc_vf_point> points;std::string why;if(curve_table(*curve,points,why)){ProfileJson deltas=ProfileJson::object();for(uint32_t i=0;i<curve->count;++i)deltas[std::to_string(curve->deltas[i].idx)]=curve->deltas[i].delta_khz;doc["vf_deltas"]=std::move(deltas);}else missing("V/F delta table NOT captured ("+why+")");}
            dc_cl_statics statics{};statics.size=sizeof(statics);if(has_caps){if(caps->present&DC_C_PL_MIN){statics.pl_min_state=DC_CL_STATIC_VALUE;statics.pl_min_mw=caps->pl_min_mw;}if(caps->present&DC_C_PL_MAX){statics.pl_max_state=DC_CL_STATIC_VALUE;statics.pl_max_mw=caps->pl_max_mw;}if(caps->present&DC_C_PL_DEF){statics.pl_def_state=DC_CL_STATIC_VALUE;statics.pl_def_mw=caps->pl_def_mw;}}
            if(api_.power){int32_t has=0;uint32_t board=0;dc_error error{};error.size=sizeof(error);if(retry(api_.power,gpu_,&statics,&has,&board,&error)==DC_OK&&has&&board&&board!=UINT32_MAX)doc["power_limit_mw"]=board;else if(has_caps&&(caps->present&(DC_C_PL_MIN|DC_C_PL_MAX))==(DC_C_PL_MIN|DC_C_PL_MAX))missing("Configured power limit NOT captured");}
            const auto current_problem=[&](int which){if(!api_.current_limit_error)return std::string{};char message[2048]{};size_t needed=0;if(api_.current_limit_error(gpu_,which,message,sizeof(message),&needed)!=DC_OK||needed>sizeof(message)||!std::memchr(message,0,sizeof(message)))return std::string("Current-limit diagnostics unreadable");return std::string(message);};
            if(api_.current_limits){auto rows=std::make_unique<std::array<dc_current_row,32>>();for(auto& r:*rows)r.size=sizeof(r);uint32_t count=0;const auto status=retry(api_.current_limits,gpu_,confirm_clamp,this,rows->data(),32u,&count);const auto problem=current_problem(DC_CL_READ_ERROR);
                if(status==DC_OK&&count<=32){std::set<uint32_t> seen;for(uint32_t i=0;i<count;++i){const auto& r=(*rows)[i];if(r.policy>=32||!seen.insert(r.policy).second){missing("Current-limit row identity NOT captured");continue;}
                    // A named current above its maximum was derived by the driver from the board
                    // request, which is saved and derives it again.
                    if(r.maximum_ma>0&&r.minimum_ma<=r.maximum_ma&&r.requested_ma>r.maximum_ma&&r.requested_ma<UINT32_MAX){if(derived){const auto end=static_cast<const char*>(std::memchr(r.label,0,sizeof(r.label)));derived->push_back({r.policy,end&&end!=r.label?std::string(r.label,end):"Policy "+std::to_string(r.policy)});}continue;}
                    doc["current_limits_ma"][std::to_string(r.policy)]=r.requested_ma;}}else if(status!=DC_E_UNAVAILABLE&&status!=DC_E_UNRECOGNIZED)missing("Current limits NOT captured");if(!problem.empty())missing("Current limits NOT captured ("+problem+")");const auto note=current_problem(DC_CL_ERROR);if(!note.empty())doc["current_limits_note"]=note;}
            if(api_.policy_read&&api_.power){auto rows=std::make_unique<std::array<dc_policy_row,32>>();for(auto& r:*rows)r.size=sizeof(r);uint32_t count=0;dc_error error{};error.size=sizeof(error);PolicyInputs inputs{this,statics};const auto status=retry(api_.policy_read,gpu_,confirm_clamp,this,policy_inputs,&inputs,rows->data(),32u,&count,&error);const auto problem=current_problem(DC_CL_READ_ERROR);
                if(status==DC_OK&&count<=32&&problem.empty()){ProfileJson policies=ProfileJson::object(),pins=ProfileJson::object(),labels=ProfileJson::object();std::set<uint32_t> seen;
                    for(uint32_t i=0;i<count;++i){const auto& r=(*rows)[i];if(r.policy>=32||r.type>255||r.channel>255||r.requested<0||r.requested>UINT32_MAX||!seen.insert(r.policy).second){missing("Power policy identity/request NOT captured");continue;}const auto key=std::to_string(r.policy);if(r.writable&&r.consistent&&(r.unit==0||r.unit==1))policies[key]={{"value",r.requested},{"channel",r.channel},{"type",r.type}};
                        if(cmd.annotation_snapshot){ScopedCurrent row;row.key=ScopedKey::policy_request(r.policy);row.binding=policy_binding(r);row.channel=r.channel;row.policy_type=r.type;row.fresh=true;const auto label=cmd.annotation_snapshot->get({id->uuid,id->slot},row);if(!label.empty())labels[key]={{"name",label},{"channel",r.channel},{"type",r.type}};}}
                    if(api_.pins_get){uint32_t ids[32]{};int64_t values[32]{};uint32_t n=0;if(api_.pins_get(gpu_,ids,values,32,&n)==DC_OK&&n<=32){std::set<uint32_t> unique;for(uint32_t k=0;k<n;++k){const auto found=std::find_if(rows->begin(),rows->begin()+count,[&](const auto& r){return r.policy==ids[k];});if(found==rows->begin()+count||values[k]<0||values[k]>UINT32_MAX||!unique.insert(ids[k]).second){missing("Power policy pin NOT captured");continue;}pins[std::to_string(ids[k])]={{"value",values[k]},{"channel",found->channel},{"type",found->type}};}}else missing("Power policy pins NOT captured");}
                    doc["power_policies"]=std::move(policies);if(!pins.empty())doc["power_policy_pins"]=std::move(pins);if(!labels.empty())doc["power_policy_names"]=std::move(labels);
                }else if(!problem.empty()||(status!=DC_E_UNAVAILABLE&&status!=DC_E_UNRECOGNIZED))missing("Power policies NOT captured"+(problem.empty()?std::string{}:" ("+problem+")"));}
            if(api_.fan_state){auto fans=std::make_unique<dc_fan_state>();fans->size=sizeof(*fans);const auto status=retry(api_.fan_state,gpu_,fans.get());if(status==DC_OK&&fans->count){try{auto captured=capture_fan_profile(*id,*fans);doc["fan_control_state"]=captured["fan_control_state"];doc["fan_pct"]=fans->fans[0].level;bool uniform=true;for(uint32_t i=1;i<fans->count;++i)uniform=uniform&&fans->fans[i].manual==fans->fans[0].manual;if(uniform)doc["fan_manual"]=fans->fans[0].manual!=0;}catch(const std::exception& e){missing(std::string("Fan policy NOT captured (")+e.what()+")");}}else if(status==DC_E_FAILED||(has_caps&&(caps->present&(DC_C_FAN_MIN|DC_C_FAN_MAX))))missing("Fan policy NOT captured");}
            if(api_.boost){int32_t value=0;if(retry(api_.boost,gpu_,&value)==DC_OK&&value>=0&&value<=100)doc["volt_boost_pct"]=value;}
            constexpr const char* rail_names[]={"reliability","alt_reliability","overvoltage","vmin"};dc_rails_limit_set limits{};limits.size=sizeof(limits);const bool limits_ok=retry(api_.rails.limits,gpu_,&limits)==DC_OK&&limits.size==sizeof(limits)&&!(limits.present&~3u);dc_rails_hold_record hold{};hold.size=sizeof(hold);const auto hold_reader=api_.rails.hold?api_.rails.hold:api_.tuning.headroom_record;const bool hold_ok=retry(hold_reader,gpu_,&hold)==DC_OK&&hold.size==sizeof(hold)&&(hold.present==0||(hold.present==1&&hold.rail>=0&&hold.rail<2));
            const auto other_raise=outside_raise();
            for(int rail=0;rail<2;++rail){uint32_t fields=0;if(!api_.rails.fields||retry(api_.rails.fields,gpu_,rail,&fields)!=DC_OK||fields!=4)continue;if(!limits_ok||!(limits.present&(1u<<rail))||!limits.rails[rail].has_base){missing("Per-rail limits NOT captured (rail "+std::to_string(rail)+")");continue;}if((hold_reader&&!hold_ok)||(!hold_reader&&tuning_&&tuning_->state().headroom)){missing("Per-rail user requests NOT captured (headroom record unreadable)");continue;}ProfileJson raw=ProfileJson::object(),absolute=ProfileJson::object();bool valid=true;for(uint32_t f=0;f<4;++f){const auto& r=limits.rails[rail];const double n=r.fields[f]*1000;const auto rounded=std::nearbyint(n);if(!std::isfinite(n)||rounded<INT32_MIN||rounded>INT32_MAX||std::abs(n-rounded)>0.000001||!std::isfinite(r.base[f])){valid=false;break;}int32_t value=static_cast<int32_t>(rounded);if(hold_ok&&hold.present&&hold.rail==rail&&hold.has_written[f]&&hold.has_prior[f]&&value==hold.written_uv[f])value=hold.prior_uv[f];if(other_raise)value=static_cast<int32_t>(other_raise->without(rail,f,value));raw[rail_names[f]]=value;absolute[rail_names[f]]=r.base[f]+double(value)/1000;}if(valid){doc["rail_limits_uv"][std::to_string(rail)]=std::move(raw);doc["rail_limits_mv"][std::to_string(rail)]=std::move(absolute);}else missing("Per-rail limits NOT captured (invalid signed request)");}
            auto domain_requests=std::make_unique<dc_clkdom_requests>();domain_requests->size=sizeof(*domain_requests);const bool requests_ok=retry(api_.clkdom_requests,gpu_,domain_requests.get())==DC_OK&&domain_requests->size==sizeof(*domain_requests)&&domain_requests->count<=DC_CLKDOM_SLOTS;
            std::set<uint32_t> controls;if(api_.clkdom_controls){uint32_t selected[DC_CLKDOM_SLOTS]{};size_t n=0;if(retry(api_.clkdom_controls,gpu_,selected,static_cast<size_t>(DC_CLKDOM_SLOTS),&n)==DC_OK&&n<=DC_CLKDOM_SLOTS){for(size_t i=0;i<n;++i)if(selected[i]<32&&selected[i]!=0)controls.insert(selected[i]);}else missing("Clock-domain selection NOT captured");}
            if(api_.clkdom_domains&&api_.clkdom_offered){uint32_t selected[DC_CLKDOM_SLOTS]{};size_t n=0;if(retry(api_.clkdom_domains,gpu_,selected,static_cast<size_t>(DC_CLKDOM_SLOTS),&n)==DC_OK&&n<=DC_CLKDOM_SLOTS&&std::find(selected,selected+n,2u)!=selected+n&&api_.clkdom_offered(gpu_,2))controls.insert(2);}
            for(auto domain:controls){const auto begin=domain_requests->rows,end=begin+(requests_ok?domain_requests->count:0u);const auto found=requests_ok?std::find_if(begin,end,[&](const auto& r){return r.domain==domain;}):end;if(!requests_ok||found==end||std::count_if(begin,end,[&](const auto& r){return r.domain==domain;})!=1){missing("Clock control "+std::to_string(domain)+" NOT captured");continue;}doc["clock_domain_offsets_mhz"][std::to_string(domain)]=double(found->freq_khz)/1000;}
            if(api_.rail_cap){const auto capture_offset=[&](int64_t rail,int32_t selected,int64_t domain){dc_rail_offset_capability cap{};cap.size=sizeof(cap);const auto status=retry(api_.rail_cap,gpu_,rail,selected,domain,&cap);if(status!=DC_OK||!cap.available||!cap.has_domain||cap.domain<0||cap.domain>=32||!cap.has_value)return std::optional<dc_rail_offset_capability>{};const double uv=cap.value_mv*1000;if(!std::isfinite(uv)||uv<INT32_MIN||uv>INT32_MAX||std::abs(uv-std::nearbyint(uv))>0.000001)return std::optional<dc_rail_offset_capability>{};return std::optional<dc_rail_offset_capability>{cap};};
                const auto nv=capture_offset(0,1,0);if(nv&&nv->domain==0)doc["nvvdd_offset_mv"]=nv->value_mv;else{dc_clkdom_layout layout{};layout.size=sizeof(layout);if(retry(api_.clkdom_layout,gpu_,&layout)==DC_OK&&layout.has_nvvdd_uv)missing("NVVDD offset NOT captured");}
                std::set<uint32_t> msvdd;const auto ms=capture_offset(1,0,0);if(ms)msvdd.insert(static_cast<uint32_t>(ms->domain));if(api_.msvdd_domains){for(uint32_t which=0;which<2;++which){uint32_t domains[32]{};size_t n=0;if(retry(api_.msvdd_domains,gpu_,which,domains,size_t{32},&n)==DC_OK&&n<=32){for(size_t i=0;i<n;++i)if(domains[i]<32)msvdd.insert(domains[i]);else missing("MSVDD domain identity NOT captured");}else missing("MSVDD request history NOT captured");}}else if(ms)missing("MSVDD request history NOT captured (interface unavailable)");
                for(auto domain:msvdd){const auto cap=capture_offset(1,1,domain);if(cap&&cap->domain==domain)doc["msvdd_offsets_mv"][std::to_string(domain)]=cap->value_mv;else missing("MSVDD request at control "+std::to_string(domain)+" NOT captured");}}
            bool required_xoc=false;
            if(!doc["rail_limits_mv"].empty()){dc_request_envelopes env{};env.size=sizeof(env);if(!api_.envelopes||api_.envelopes(&env)!=DC_OK||env.size!=sizeof(env)||!std::isfinite(env.volt_limit_max_mv)){missing("Per-rail limit envelope NOT determined");required_xoc=true;}else for(const auto& rail:doc["rail_limits_mv"])for(const auto& value:rail)required_xoc=required_xoc||value.get<double>()>env.volt_limit_max_mv;}
            if(!doc["nvvdd_offset_mv"].is_null()){const auto value=doc["nvvdd_offset_mv"].get<double>();required_xoc=required_xoc||value< -100||value>200;}
            if(doc["clock_domain_offsets_mhz"].contains("2"))required_xoc=required_xoc||doc["clock_domain_offsets_mhz"]["2"].get<double>()!=0;
            for(const auto& value:doc["msvdd_offsets_mv"])required_xoc=required_xoc||value.get<double>()!=0;
            if(!doc["power_limit_mw"].is_null()){const auto value=doc["power_limit_mw"].get<uint32_t>();const auto low=has_caps&&(caps->present&DC_C_PL_MIN)?caps->pl_min_mw:50000u;const auto high=has_caps&&(caps->present&DC_C_PL_MAX)?caps->pl_max_mw:400000u;required_xoc=required_xoc||value<low||value>high;}
            if(i2c_session_){try{const auto captured=i2c_session_->capture_full_profile();doc["i2c"]=captured.i2c;required_xoc=required_xoc||captured.requires_xoc;for(const auto& message:captured.incomplete)missing(message);}catch(const std::exception& e){missing(std::string("I2C state NOT captured (")+e.what()+")");}}
            bool full_xoc=false;const bool xoc_known=current_xoc(full_xoc);if(xoc_known||required_xoc)doc["xoc"]=full_xoc||required_xoc;
            if(!identity(*id))throw std::runtime_error("Adapter changed during full-profile capture");return doc;
    }
    static void deliver_capture(const Command& cmd, ProfileJson document, ActionResult& result) {
        if (cmd.return_captured_profile)
            result.captured_profile = std::make_shared<const ProfileJson>(std::move(document));
        else
            write_profile(cmd.profile_path, document);
        result.ok = true;
    }
    ActionResult save_full_profile(const Command& cmd) {
        ActionResult out;
        try {
            if (cmd.profile_path.empty() && !cmd.return_captured_profile) throw std::runtime_error("Choose a full-profile path");
            std::vector<std::pair<uint32_t, std::string>> derived;
            auto doc = capture_full_document(cmd, &derived);
            out.message = cmd.return_captured_profile ? "Full tune captured" : "Full tune saved; no settings applied";
            if (!derived.empty()) out.message += "; " + derived_current_note(derived);
            if (!doc["incomplete"].empty()) out.message += "; incomplete: " + doc["incomplete"].dump();
            deliver_capture(cmd, std::move(doc), out);
            out.omitted_derived_currents = std::move(derived);
        } catch (const std::exception& e) { out.message = std::string("Full capture failed: ") + e.what(); }
        return out;
    }

    ActionResult profile_action(const Command& cmd,const ProfileJson* in_memory=nullptr,bool preflight=false,bool verify=false,const std::vector<Undo>* memory_originals=nullptr) {
        ActionResult result{}; const bool save = cmd.operation == Command::Operation::save_profile;
        if (!in_memory && cmd.profile_path.empty() && !(save && cmd.return_captured_profile)) { result.message = "Choose a profile path"; return result; }
        bool aggregate_stored = false;
        try {
            ProfileJson doc;
            if (!save) doc = in_memory?*in_memory:read_profile(cmd.profile_path);
            if (!save && !in_memory) doc = follow_card(std::move(doc), last_.identity.uuid, last_.identity.slot);
            if (!api_.lock || !api_.unlock || api_.lock(gpu_) != DC_OK) { result.message = "Could not lock GPU for profile"; return result; }
            struct Unlock { CoreApi& api; dc_gpu* gpu; ~Unlock() { api.unlock(gpu); } } unlock{api_, gpu_};
            dc_gpu_identity id{}; if (!identity(id)) { result.message = "A verified GPU identity and slot are required for profiles"; return result; }
            const bool python_profile = !save && doc.is_object() && doc.contains("scope");
            if (python_profile) doc = import_python_tuning(doc, id);
            else if (!id.uuid[0]) { result.message = "A verified GPU UUID is required for native profiles"; return result; }
            if (save) doc = {{"format", "druta-native-daily"}, {"version", 1}, {"target", {{"uuid", id.uuid}, {"slot", id.slot}}}, {"controls", ProfileJson::object()}};
            else {
                const bool v1 = keys_are(doc, {"format", "version", "target", "controls"}) && doc["version"] == 1;
                const bool v2 = keys_are(doc, {"format", "version", "target", "controls", "advanced"}) && doc["version"] == 2 && doc["advanced"].is_array();
                if ((!v1 && !v2) || doc["format"] != "druta-native-daily" || !doc["version"].is_number_integer() || !keys_are(doc["target"], {"uuid", "slot"}) || doc["target"]["uuid"] != id.uuid || doc["target"]["slot"] != id.slot || !doc["controls"].is_object() || (doc["controls"].empty() && (!v2 || doc["advanced"].empty()))) throw std::runtime_error("invalid profile format or target adapter");
                for (auto it = doc["controls"].begin(); it != doc["controls"].end(); ++it) if (it.key() != "power" && it.key() != "memory" && it.key() != "core" && it.key() != "fan" && it.key() != "boost") throw std::runtime_error("unknown profile control");
            }
            std::vector<ProfileItem> items; std::string included, omitted;
            for (const auto& spec : {std::pair<ControlId, const char*>{ControlId::power, "power"}, {ControlId::memory, "memory"}, {ControlId::boost, "boost"}, {ControlId::fan, "fan"}, {ControlId::core, "core"}}) {
                if (!save && !doc["controls"].contains(spec.second)) continue;
                ProfileItem item; std::string why; const ProfileJson* desired = save ? nullptr : &doc["controls"][spec.second];
                if (!profile_item(spec.first, desired, item, why)) { if (!save) throw std::runtime_error(std::string(spec.second) + ": " + why); if (!omitted.empty()) omitted += "; "; omitted += std::string(spec.second) + " (" + why + ")"; continue; }
                if(memory_originals&&spec.first==ControlId::memory){const auto original=std::find_if(memory_originals->begin(),memory_originals->end(),[](const auto& p){return p.control==ControlId::memory;});
                    if(original==memory_originals->end()||item.undo.value!=original->value||item.undo.scale!=original->scale)throw std::runtime_error("Memory request changed during catalog preparation; original baseline retained");
                    item.command.expected_request_raw=original->value;
                }
                if (save) { if (!included.empty()) included += ", "; included += spec.second; doc["controls"][spec.second] = item.data; } else if (item.changed) items.push_back(std::move(item));
            }
            if (save) {
                read_advanced(true); ProfileJson advanced = ProfileJson::array();
                for (const auto& entry : last_.advanced_controls) {
                    Undo captured{}; std::string why;
                    if (entry.state.availability != Availability::available || !entry.state.writable || !advanced_capture(entry.id, captured, why) || !advanced_preflight(entry.id, captured.value, captured, why)) { if (!omitted.empty()) omitted += "; "; omitted += entry.label + " (" + (why.empty() ? "not currently qualified" : why) + ")"; continue; }
                    const char* kind = entry.id.kind == AdvancedKind::clock_domain ? "clock_domain" : entry.id.kind == AdvancedKind::nvvdd ? "nvvdd" : "msvdd";
                    advanced.push_back({{"kind", kind}, {"domain", entry.id.domain}, {"value", captured.value}, {"unit", entry.id.kind == AdvancedKind::clock_domain ? "kHz" : "uV"}});
                    if (!included.empty()) included += ", "; included += entry.label;
                }
                if (!advanced.empty()) { doc["version"] = 2; doc["advanced"] = std::move(advanced); }
            } else if (doc["version"] == 2) {
                if (doc["advanced"].size() > 34) throw std::runtime_error("too many advanced controls");
                std::vector<AdvancedId> seen;
                for (const auto& entry : doc["advanced"]) {
                    if (!keys_are(entry, {"kind", "domain", "value", "unit"}) || !entry["kind"].is_string() || !entry["domain"].is_number_integer() || !entry["value"].is_number_integer()) throw std::runtime_error("invalid advanced profile entry");
                    const auto kind = entry["kind"].get<std::string>(); AdvancedId selected{};
                    if (kind == "clock_domain") selected.kind = AdvancedKind::clock_domain; else if (kind == "nvvdd") selected.kind = AdvancedKind::nvvdd; else if (kind == "msvdd") selected.kind = AdvancedKind::msvdd; else throw std::runtime_error("unknown advanced control kind");
                    if (entry["domain"].is_number_unsigned() && entry["domain"].get<uint64_t>() >= DC_CLKDOM_SLOTS) throw std::runtime_error("invalid advanced control index");
                    auto domain = entry["domain"].get<int64_t>();
                    if (domain < 0 || domain >= DC_CLKDOM_SLOTS || (selected.kind == AdvancedKind::nvvdd && domain != 0)) throw std::runtime_error("invalid advanced control index"); selected.domain = static_cast<uint32_t>(domain);
                    if (entry["value"].is_number_unsigned() && entry["value"].get<uint64_t>() > INT32_MAX) throw std::runtime_error("advanced request outside signed range");
                    auto raw = entry["value"].get<int64_t>(); if (raw < INT32_MIN || raw > INT32_MAX || entry["unit"] != (selected.kind == AdvancedKind::clock_domain ? "kHz" : "uV")) throw std::runtime_error("invalid advanced request units or value");
                    if (std::find_if(seen.begin(), seen.end(), [&](const AdvancedId& old) { return advanced_equal(old, selected); }) != seen.end()) throw std::runtime_error("duplicate advanced profile control"); seen.push_back(selected);
                    ProfileItem item; std::string why, unused; const bool strict = advanced_preflight(selected, static_cast<int32_t>(raw), item.undo, why);
                    // An offset that goes back to zero is sent as the row's own Stock, which needs no verified clock or XOC.
                    if (!strict && (raw != 0 || !advanced_preflight(selected, 0, item.undo, unused, true))) throw std::runtime_error("advanced profile: " + why);
                    item.command.operation = strict ? Command::Operation::apply : Command::Operation::stock; item.command.advanced = selected; item.command.expected_binding = advanced_binding(selected, item.undo.advanced_layout, item.undo.clock_mode); item.command.value = raw / 1000.0;
                    if(catalog_memory_guard_&&selected.kind==AdvancedKind::clock_domain&&selected.domain==2){item.undo.attempted_memory=static_cast<int32_t>(raw);item.command.expected_request_raw=item.undo.value;}
                    if(memory_originals&&selected.kind==AdvancedKind::clock_domain&&selected.domain==2){const auto original=std::find_if(memory_originals->begin(),memory_originals->end(),[](const auto& p){return p.advanced_entry&&p.advanced.kind==AdvancedKind::clock_domain&&p.advanced.domain==2;});
                        if(original==memory_originals->end()||item.undo.value!=original->value||!layout_equal(item.undo.advanced_layout,original->advanced_layout))throw std::runtime_error("Additional memory request changed during catalog preparation; original baseline retained");
                        item.command.expected_request_raw=original->value;
                    }
                    if (std::abs(item.command.value * 1000 - raw) > 0.000001) throw std::runtime_error("advanced profile request is not exactly representable");
                    item.changed = item.undo.value != raw; if (item.changed) items.push_back(std::move(item));
                }
            }
            if (save) { if (doc["controls"].empty() && !doc.contains("advanced")) throw std::runtime_error("no fully qualified controls to save"); deliver_capture(cmd, std::move(doc), result); result.message = (cmd.return_captured_profile ? "Native daily profile captured. Included: " : "Native daily profile saved. Included: ") + included + "." + (omitted.empty() ? "" : " Omitted: " + omitted + ".") + " Core curve, individual policy rows, and rail limits are not saved."; return result; }
            if(verify){result.ok=items.empty();result.message=result.ok?"Final selected Daily / Advanced requests verified":"A selected Daily / Advanced request changed after another component";return result;}
            if(preflight){result.ok=true;result.message="Daily / Advanced profile fresh preflight passed";return result;}
            if (items.empty()) { result.ok = true; result.message = python_profile ? "Python tuning action already matches current request" : "Profile already matches current requests; core curve is not saved"; return result; }
            // Only changed items are written, so an unchanged gated control does not block.
            if (hold_owned()) {
                std::string gated;
                for (const auto& item : items) if (!hold_compatible(item.command)) {
                    const std::string name = item.command.advanced ? (item.command.advanced->kind == AdvancedKind::clock_domain ? "clock-domain offset" : "voltage offset") : label(item.command.control);
                    if (gated.find(name) == std::string::npos) gated += (gated.empty() ? "" : ", ") + name;
                }
                if (!gated.empty()) { result.message = "Release the owned V/F hold before loading this profile; it changes " + gated + ". No writes issued"; return result; }
            }
            HistoryScope history(*this,"load-daily",[this,&doc]{return history_components({{"selected Daily",doc}});},true);
            before_history("load-daily",[]{return ProfileJson();});
            Undo aggregate{}; aggregate.control = ControlId::count; remember(aggregate); aggregate_stored = true;
            suppress_undo_ = true;
            struct Reset { bool& flag; ~Reset() { flag = false; } } reset{suppress_undo_};
            for (const auto& item : items) { undo_.back().group.push_back(item.undo); auto step = execute(item.command); if (!step.may_have_changed) undo_.back().group.pop_back(); result.may_have_changed = result.may_have_changed || step.may_have_changed; if (!step.ok) { if (undo_.back().group.empty()) { undo_.pop_back(); aggregate_stored = false; } result.message = "Profile partially applied: " + step.message + (aggregate_stored ? "; aggregate Undo retained" : "; no writes were issued"); return result; } }
            if (undo_.back().group.empty()) undo_.pop_back();
            result.ok = true; result.message = python_profile ? "Python tuning action profile applied" : "Native daily profile applied; core curve is not saved"; return result;
        } catch (const std::exception& e) { result.message = std::string("Profile failed: ") + e.what() + (aggregate_stored ? "; aggregate Undo retained" : ""); result.may_have_changed = aggregate_stored; return result; }
    }

    struct CatalogPrepared {
        ProfileScope scope=ProfileScope::unsupported;std::string name;ProfileJson document;
        std::optional<Command> curve;std::optional<TimingBatchPlan> timing;
        std::optional<PythonPowerProfile> power;
        std::optional<IcxProfilePlan> icx; std::optional<I2cProfilePlan> i2c;
        std::optional<PowerIntegralPlan> integral;std::optional<VoltagePolicyRequest> voltage_policy;
        std::optional<VoltageTablesPlan> voltage_tables;std::optional<VoltageLimitsPlan> voltage_limits;
        std::optional<PowerSavingPlan> power_saving;std::optional<ClockGatingPlan> clock_gating;
        std::vector<Undo> memory_originals;
    };
    std::vector<Undo> catalog_memory_originals(const ProfileJson& document){
        const auto info=inspect_profile(document);const bool selected=std::any_of(info.targets.begin(),info.targets.end(),[](const auto& t){return t=="clock:memory"||t=="clock:domain:2";});
        if(!selected)return {};dc_gpu_identity id{};if(!identity(id))throw std::runtime_error("Memory profile identity changed");
        auto native=document;if(!native.contains("format")&&native.contains("scope"))native=import_python_tuning(native,id);
        std::vector<Undo> originals;
        if(native.contains("controls")&&native["controls"].contains("memory")){auto item=std::make_unique<ProfileItem>();std::string why;
            if(!profile_item(ControlId::memory,&native["controls"]["memory"],*item,why))throw std::runtime_error("Memory profile baseline: "+why);
            item->undo.attempted_memory=item->data["value"].get<int32_t>();originals.push_back(std::move(item->undo));}
        if(native.contains("advanced"))for(const auto& entry:native["advanced"])if(entry["kind"]=="clock_domain"&&entry["domain"]==2){auto prior=std::make_unique<Undo>();std::string why;
            const auto desired=entry["value"].get<int32_t>();if(!advanced_preflight({AdvancedKind::clock_domain,2},desired,*prior,why,desired==0))throw std::runtime_error("Additional memory profile baseline: "+why);
            prior->attempted_memory=desired;originals.push_back(std::move(*prior));}
        if(originals.empty())throw std::runtime_error("Selected memory profile has no qualified typed writer");return originals;
    }
    void verify_catalog_memory_originals(const std::vector<Undo>& originals){for(const auto& prior:originals){
        if(prior.advanced_entry){auto current=std::make_unique<Undo>();std::string why;if(!advanced_capture(prior.advanced,*current,why)||current->value!=prior.value||!layout_equal(current->advanced_layout,prior.advanced_layout))throw std::runtime_error("Additional memory original value or geometry changed since whole-profile preflight");}
        else{auto current=std::make_unique<ProfileItem>();std::string why;if(!profile_item(ControlId::memory,nullptr,*current,why)||current->undo.value!=prior.value||current->undo.scale!=prior.scale)throw std::runtime_error("Memory original value or scale changed since whole-profile preflight");}
    }}
    ActionResult verify_catalog_timing(const TimingBatchPlan& plan){
        ActionResult result;dc_gpu_identity id{};
        if(!timings_||!identity(id)){result.message="Final timing target unavailable";return result;}
        std::vector<TimingRequest> requests;for(const auto& field:plan.fields)requests.push_back({field.field,field.value});
        const auto current=timings_->preview(requests);
        // The saved band's identity was checked before any write. After an
        // explicit memory request, inspect the same selected fields through a
        // freshly qualified top-band preview; never rewrite saved metadata or
        // use this inspection to authorize a timing SET in the new band.
        result.ok=identity(id)&&current.ok&&current.no_change&&current.slot==plan.slot&&current.codename==plan.codename&&current.helper_token==plan.helper_token&&current.fields.size()==plan.fields.size();
        for(size_t i=0;result.ok&&i<plan.fields.size();++i){const auto& expected=plan.fields[i];const auto& actual=current.fields[i];
            result.ok=actual.field==expected.field&&actual.reg==expected.reg&&actual.offset==expected.offset&&actual.mask==expected.mask&&actual.value==expected.value;}
        result.message=result.ok?"Selected timing values and original geometry verified in the current qualified band":"Final selected timing values, helper, geometry or qualified band differ";return result;
    }
    static bool memory_receipt(const Undo& item){
        if(item.control==ControlId::memory||(item.advanced_entry&&item.advanced.kind==AdvancedKind::clock_domain&&item.advanced.domain==2))return true;
        return std::any_of(item.group.begin(),item.group.end(),[](const auto& child){return memory_receipt(child);})||std::any_of(item.completed.begin(),item.completed.end(),[](const auto& child){return memory_receipt(child);});
    }
    static bool timing_receipt(const Undo& item){
        if(item.catalog_timing)return true;
        return std::any_of(item.group.begin(),item.group.end(),[](const auto& child){return timing_receipt(child);})||std::any_of(item.completed.begin(),item.completed.end(),[](const auto& child){return timing_receipt(child);});
    }
    static std::vector<PythonPowerRow> python_power_rows(const PowerSnapshot& power) {
        std::vector<PythonPowerRow> out;for(const auto& row:power.rows){PythonPowerRow r;
            if(row.minimum<0||row.minimum>UINT32_MAX||row.maximum<0||row.maximum>UINT32_MAX||row.requested<0||row.requested>UINT32_MAX)throw std::runtime_error("Power row is not a canonical unsigned request");
            r.policy=row.policy;r.type=row.type;r.channel=row.channel;r.minimum=static_cast<uint32_t>(row.minimum);r.maximum=static_cast<uint32_t>(row.maximum);r.requested=static_cast<uint32_t>(row.requested);
            if(row.unit==0)r.unit="mW";else if(row.unit==1)r.unit="mA";
            r.board=row.board!=0;r.named_current=row.named_current!=0;r.writable=row.writable!=0;r.consistent=row.consistent!=0;out.push_back(r);
        }return out;
    }
    static int32_t full_integer(const ProfileJson& value,double multiplier=1) {
        if(!value.is_number())throw std::runtime_error("Full-tune request must be numeric");
        const double n=value.get<double>()*multiplier,rounded=std::round(n);
        if(!std::isfinite(n)||rounded<INT32_MIN||rounded>INT32_MAX||std::abs(n-rounded)>0.000001)
            throw std::runtime_error("Full-tune request cannot be represented exactly in native units");
        return static_cast<int32_t>(rounded);
    }
    void full_target(const ProfileJson& source,const dc_gpu_identity& id) {
        const auto& d=source.at("device");
        if(d.at("slot")!=id.slot||(d.contains("uuid")&&!d["uuid"].is_null()&&!d["uuid"].get<std::string>().empty()&&d["uuid"]!=id.uuid))
            throw std::runtime_error("Full-tune adapter UUID or slot differs");
        if(!id.uuid[0])throw std::runtime_error("Full-tune import requires a fresh paired adapter UUID");
    }
    std::vector<ProfileComponent> expand_full_tune(const ProfileComponent& component) {
        const auto info=describe_python_full_profile(component.document);const auto& source=python_full_source(component.document);
        dc_gpu_identity id{};if(!identity(id))throw std::runtime_error("Fresh full-tune identity unavailable");full_target(source,id);
        std::vector<ProfileComponent> out;const ProfileJson target={{"uuid",id.uuid},{"slot",id.slot}};
        const auto present=[&](const char* name){return source.contains(name)&&!source[name].is_null();};
        for(const auto& selected:info.targets){
            if(selected=="annotation:power"||selected=="power:*"||selected=="i2c:controller"||(selected=="clock:core"&&present("vf_deltas")&&!source["vf_deltas"].empty())){
                out.push_back({component.name+" / "+selected,select_python_full_profile(component.document,{selected})});continue;
            }
            ProfileJson doc={{"format","druta-native-daily"},{"version",2},{"target",target},{"controls",ProfileJson::object()},{"advanced",ProfileJson::array()}};
            auto& controls=doc["controls"];auto& advanced=doc["advanced"];
            if(selected=="clock:core"){
                if(present("clock_domain_offsets_mhz")&&source["clock_domain_offsets_mhz"].contains("0"))
                    advanced.push_back({{"kind","clock_domain"},{"domain",0},{"value",full_integer(source["clock_domain_offsets_mhz"]["0"],1000)},{"unit","kHz"}});
                else controls["core"]={{"value",full_integer(source.at("core_off_mhz"))},{"unit","MHz"}};
            }else if(selected=="clock:memory"){
                dc_mem_offset_scale scale{};if(!api_.scale||retry(api_.scale,gpu_,&scale)!=DC_OK||!scale.scale||!std::memchr(scale.unit,0,sizeof(scale.unit)))throw std::runtime_error("Current memory units unavailable");
                bool same_memory=true;dc_capabilities caps{};caps.size=sizeof(caps);
                const auto& device=source.at("device");if(device.contains("mem_type_id")&&!device["mem_type_id"].is_null()&&api_.capabilities&&retry(api_.capabilities,gpu_,&caps)==DC_OK&&(caps.present&DC_C_MEM_TYPE_ID))same_memory=device["mem_type_id"]==caps.mem_type_id;
                if(!same_memory&&!present("mem_off_true_mhz"))throw std::runtime_error("Memory type differs and full tune has only historical driver units");
                const auto value=present("mem_off_units")&&same_memory?full_integer(source["mem_off_units"]):full_integer(source.at("mem_off_true_mhz"),scale.scale);
                controls["memory"]={{"value",value},{"unit",scale.unit},{"scale",scale.scale}};
            }else if(selected=="voltage:boost")controls["boost"]={{"value",full_integer(source.at("volt_boost_pct"))},{"unit","%"}};
            else if(selected=="fan:policy"){
                if(present("fan_control_state"))doc={{"format","druta-native-fan"},{"version",1},{"target",target},{"fan_control_state",source["fan_control_state"]}};
                else {if(!present("fan_manual"))throw std::runtime_error("Full-tune fan duty has no saved control policy");const bool manual=source["fan_manual"].get<bool>();if(manual&&!present("fan_pct"))throw std::runtime_error("Full-tune manual fan request has no saved level");
                    controls["fan"]={{"mode",manual?"manual":"auto"},{"value",manual?full_integer(source["fan_pct"]):0},{"unit","%"}};}
            }else if(selected=="voltage:nvvdd-offset")advanced.push_back({{"kind","nvvdd"},{"domain",0},{"value",full_integer(source.at("nvvdd_offset_mv"),1000)},{"unit","uV"}});
            else if(selected.compare(0,21,"voltage:msvdd-offset:")==0){const auto domain=selected.substr(21);advanced.push_back({{"kind","msvdd"},{"domain",std::stoul(domain)},{"value",full_integer(source.at("msvdd_offsets_mv").at(domain),1000)},{"unit","uV"}});}
            else if(selected.compare(0,13,"clock:domain:")==0){const auto domain=selected.substr(13);advanced.push_back({{"kind","clock_domain"},{"domain",std::stoul(domain)},{"value",full_integer(source.at("clock_domain_offsets_mhz").at(domain),1000)},{"unit","kHz"}});}
            else if(selected.compare(0,5,"rail:")==0){const auto split=selected.find(':',5);const auto rail=static_cast<uint32_t>(std::stoul(selected.substr(5,split-5))),field=static_cast<uint32_t>(std::stoul(selected.substr(split+1)));
                constexpr const char* fields[]={"reliability","alt_reliability","overvoltage","vmin"};const bool raw=source.contains("rail_limits_uv");
                std::array<RailRow,DC_RAILS_COUNT> current{};const auto fresh=scoped_capture(nullptr,&current);doc=capture_scoped_profile(fresh,{ScopedKey::rail_field(rail,field)});
                int32_t value=0;if(raw)value=full_integer(source.at("rail_limits_uv").at(std::to_string(rail)).at(fields[field]));
                else {if(!rail_service_)throw std::runtime_error("Current rail base unavailable");const auto& f=current.at(rail).fields.at(field);if(f.stale||!f.estimated_base_mv)throw std::runtime_error("Current estimated rail base unavailable");
                    value=full_integer(ProfileJson(source.at("rail_limits_mv").at(std::to_string(rail)).at(fields[field]).get<double>()-*f.estimated_base_mv),1000);}
                doc["entries"][0]["value"]=value;
            }else throw std::runtime_error("Full-tune target has no typed adapter: "+selected);
            out.push_back({component.name+" / "+selected,std::move(doc)});
        }return out;
    }
    PythonPowerProfile full_power_profile(const ProfileJson& document) {
        const auto& source=python_full_source(document);dc_gpu_identity id{};PowerSnapshot current;std::string why;
        if(!identity(id)||!power_capture(current,why))throw std::runtime_error("Fresh full-tune power capture unavailable: "+why);full_target(source,id);
        const auto has=[&](const char* key){return source.contains(key)&&!source[key].is_null();};
        PythonPowerProfile out;out.target={id.uuid,id.slot};out.current_layout_bound=true;
        out.board_mw=has("power_limit_mw")?static_cast<uint32_t>(full_integer(source["power_limit_mw"])):current.board;out.rows=python_power_rows(current);
        const auto policies=has("power_policies")?source["power_policies"]:ProfileJson::object();const auto currents=has("current_limits_ma")?source["current_limits_ma"]:ProfileJson::object();
        std::set<std::string> used_policies,used_currents;out.selected_policies.emplace();
        std::optional<BoardPowerBounds> nominal;bool nominal_read=false;
        const auto outside_nominal=[&]{if(!nominal_read){nominal_read=true;auto st=power_statics();nominal=read_board_power_bounds(st,nullptr,PowerRange::nominal);}return nominal&&!nominal->contains(out.board_mw);};
        const auto pinned=[&](const std::string& key){return has("power_policy_pins")&&source["power_policy_pins"].contains(key);};
        for(auto& row:*out.rows){if(row.board)continue;const auto key=std::to_string(row.policy);bool captured=false;
            if(policies.contains(key)){const auto& saved=policies[key];if(saved.at("type")!=row.type||saved.at("channel")!=row.channel)throw std::runtime_error("Full-tune power policy binding changed");row.requested=static_cast<uint32_t>(full_integer(saved.at("value")));used_policies.insert(key);captured=true;}
            if(currents.contains(key)){if(!row.named_current||row.unit!=std::optional<std::string>("mA"))throw std::runtime_error("Full-tune current index is not a qualified named current policy");const auto value=static_cast<uint32_t>(full_integer(currents[key]));
                // Stored above the live maximum beside a board request outside the nominal range,
                // the named current was derived from that request, which derives it again. Any
                // other value above the maximum is still refused.
                if(!captured&&!pinned(key)&&row.maximum>0&&row.minimum<=row.maximum&&value>row.maximum&&has("power_limit_mw")&&outside_nominal()){used_currents.insert(key);out.derived_currents_left.push_back(row.policy);continue;}
                if(captured&&value!=row.requested)throw std::runtime_error("Full-tune current and policy requests disagree");row.requested=value;used_currents.insert(key);captured=true;}
            if(captured)out.selected_policies->push_back(row.policy);if(currents.contains(key))out.explicit_currents.push_back(row.policy);
            if(policies.contains(key)&&!currents.contains(key)&&!(has("power_policy_pins")&&source["power_policy_pins"].contains(key)))out.derived_candidates.push_back(row.policy);
        }
        if(used_policies.size()!=policies.size()||used_currents.size()!=currents.size())throw std::runtime_error("Full-tune policy index is absent or belongs to the separate board request");
        if(has("power_policies")||has("power_policy_pins")){
            if(has("power_policy_pins"))for(auto it=source["power_policy_pins"].begin();it!=source["power_policy_pins"].end();++it){const auto policy=static_cast<uint32_t>(std::stoul(it.key()));const auto row=std::find_if(out.rows->begin(),out.rows->end(),[&](const auto& r){return r.policy==policy;});
                if(row==out.rows->end()||row->board||!it.value().is_object()||it.value().at("type")!=row->type||it.value().at("channel")!=row->channel)throw std::runtime_error("Full-tune saved pin lacks a matching policy binding");
                const auto value=static_cast<uint32_t>(full_integer(it.value().at("value")));if((policies.contains(it.key())||currents.contains(it.key()))&&value!=row->requested)throw std::runtime_error("Full-tune pin and configured policy request disagree");row->requested=value;out.pins.emplace(policy,value);if(std::find(out.selected_policies->begin(),out.selected_policies->end(),policy)==out.selected_policies->end())out.selected_policies->push_back(policy);}
        }else for(size_t i=0;i<current.pin_ids.size();++i)out.pins.emplace(current.pin_ids[i],static_cast<uint32_t>(current.pin_values[i]));
        if(!out.derived_candidates.empty()&&!has("power_limit_mw"))throw std::runtime_error("Full-tune unpinned policy restoration requires its captured board request");
        validate_python_power_live(out,{id.uuid,id.slot},python_power_rows(current),false);return out;
    }
    Command catalog_curve_command(const ProfileJson& document) {
        dc_gpu_identity id{};dc_vf_delta_snapshot deltas{};dc_vf_layout layout{};std::vector<dc_vf_point> points;std::string why;
        if(!identity(id)||!curve_table(deltas,points,why,&layout)||!api_.apply_deltas||!api_.envelopes)throw std::runtime_error("Fresh qualified curve unavailable: "+why);
        dc_request_envelopes env{};env.size=sizeof(env);if(api_.envelopes(&env)!=DC_OK||env.max_abs_delta_khz<=0)throw std::runtime_error("Curve request envelope unavailable");
        auto snapshot=std::make_unique<SessionSnapshot>();snapshot->generation=1;snapshot->curve_revision=1;snapshot->selected_slot=id.slot;
        auto& data=snapshot->data;data.connected=true;data.identity=id;data.curve=points;data.curve_layout=layout;data.curve_freq_div=deltas.freq_div;data.curve_max_abs_delta_khz=env.max_abs_delta_khz;
        CurveDraft draft;draft.observe(1,points,true,deltas.freq_div);
        if(is_python_full_profile(document)){
            const auto& source=python_full_source(document);full_target(source,id);const auto& saved=source.at("vf_deltas");
            if(saved.size()!=points.size())throw std::runtime_error("Imported indexed curve does not cover exactly the current GPU points");
            // Released Python files have no historical voltage/divisor fields.
            // Bind their explicit index/delta requests to this fresh baseline;
            // never create a file claiming it was the historical geometry.
            (void)capture_curve_profile(data);draft.begin_gesture();
            for(const auto& point:points){const auto key=std::to_string(point.idx);if(!saved.contains(key))throw std::runtime_error("Imported curve indices differ from current GPU partition");const auto value=full_integer(saved[key]);if(std::abs(static_cast<int64_t>(value))>env.max_abs_delta_khz||!draft.stage_khz(point.idx,value))throw std::runtime_error("Imported curve delta is outside the current request envelope");}
            draft.end_gesture();
        }else stage_curve_profile(document,*snapshot,draft);
        Command command;command.operation=Command::Operation::apply_curve;command.expected_curve=points;command.expected_curve_freq_div=deltas.freq_div;command.expected_curve_layout=std::make_shared<const dc_vf_layout>(layout);
        for(const auto& point:draft.draft())command.curve_deltas.push_back({point.idx,point.delta_khz});return command;
    }
    ActionResult catalog_power_action(PythonPowerProfile& saved,bool preflight,bool verify=false) {
        ActionResult out;PowerSnapshot current;std::string why;dc_gpu_identity id{};
        if(!saved.rows) {out.message="Python board-only power_action requires a peer-preserving route qualification not exposed by the native binding";return out;}
        if(!identity(id)||!power_capture(current,why)){out.message="Fresh coupled power capture unavailable: "+why;return out;}
        try{
            validate_python_power_live(saved,{id.uuid,id.slot},python_power_rows(current),false);
            auto board_item=std::make_unique<ProfileItem>();const ProfileJson board_request={{"value",saved.board_mw},{"unit","mW"}};
            if(!profile_item(ControlId::power,&board_request,*board_item,why))throw std::runtime_error(why);
            // The existing typed restoration path restores every selected row
            // with pin=false, then reinstalls only verified saved pins.
            PowerSnapshot desired=current;desired.board=saved.board_mw;desired.pin_ids.clear();desired.pin_values.clear();desired.selected_policies.clear();
            const auto selected=[&](uint32_t policy){const auto row=std::find_if(saved.rows->begin(),saved.rows->end(),[&](const auto& r){return r.policy==policy;});return row!=saved.rows->end()&&python_power_selected(saved,*row);};
            for(auto& row:desired.rows){const auto it=std::find_if(saved.rows->begin(),saved.rows->end(),[&](const auto& r){return r.policy==row.policy;});if(selected(row.policy))row.requested=it->requested;if(!row.board&&selected(row.policy))desired.selected_policies.push_back(row.policy);}
            for(const auto& pin:saved.pins){desired.pin_ids.push_back(pin.first);desired.pin_values.push_back(pin.second);}
            bool same=current.board==desired.board&&current.pin_ids==desired.pin_ids&&current.pin_values==desired.pin_values;
            for(size_t i=0;i<current.rows.size();++i)if(selected(current.rows[i].policy)&&(!saved.current_layout_bound||!current.rows[i].board))same=same&&current.rows[i].requested==desired.rows[i].requested;
            if(verify){out.ok=same;out.message=same?"Final coupled power requests and pins verified":"A selected coupled power request or pin changed after another component";return out;}
            if(preflight){out.ok=true;out.message="Python coupled power requests and separate pins fresh preflight passed";return out;}
            if(same){out.ok=true;out.message="Coupled power requests and pins already match";return out;}
            before_history("power-profile",[this]{return history_power();});
            auto prior=std::make_unique<Undo>();prior->control=ControlId::power;prior->power=current;
            for(const auto& row:current.rows)if(!row.board&&(row.writable||row.named_current)&&(!derived_named(row)||pinned_policy(current,row.policy)))prior->power.selected_policies.push_back(row.policy);remember(*prior);out.may_have_changed=true;
            if(saved.current_layout_bound&&!saved.derived_candidates.empty()){
                if(api_.pins_set(gpu_,nullptr,nullptr,0)!=DC_OK)throw std::runtime_error("Full-tune pin suppression failed; Undo retained");
                std::string message;if(current.board!=saved.board_mw&&!set_board(saved.board_mw,message))throw std::runtime_error("Full-tune board request failed: "+message);
                for(const auto policy:saved.explicit_currents){PowerSnapshot now;if(!power_capture(now,why)||!power_geometry(current,now)||now.board!=saved.board_mw)throw std::runtime_error("Full-tune current phase lost qualified power readback");
                    const auto request=std::find_if(saved.rows->begin(),saved.rows->end(),[&](const auto& r){return r.policy==policy;});auto row=std::find_if(now.rows.begin(),now.rows.end(),[&](const auto& r){return r.policy==policy;});
                    if(row->requested!=request->requested){row->requested=request->requested;if(!set_policy(*row,message))throw std::runtime_error("Full-tune current request failed: "+message);}}
                PowerSnapshot derived;if(!power_capture(derived,why)||!power_geometry(current,derived)||derived.board!=saved.board_mw)throw std::runtime_error("Full-tune derived power readback unavailable or changed geometry");
                // Released full tunes keep a newly derived unpinned policy.
                // A scoped power_action instead requests every saved value.
                for(const auto policy:saved.derived_candidates){const auto old=std::find_if(current.rows.begin(),current.rows.end(),[&](const auto& r){return r.policy==policy;});const auto now=std::find_if(derived.rows.begin(),derived.rows.end(),[&](const auto& r){return r.policy==policy;});
                    if(old->requested!=now->requested){if(now->requested<0||now->requested>UINT32_MAX)throw std::runtime_error("Noncanonical derived policy request");for(auto& row:*saved.rows)if(row.policy==policy)row.requested=static_cast<uint32_t>(now->requested);for(auto& row:desired.rows)if(row.policy==policy)row.requested=now->requested;}}
                validate_python_power_live(saved,{id.uuid,id.slot},python_power_rows(derived),false);
            }
            auto target=std::make_unique<Undo>();target->control=ControlId::power;target->power=std::move(desired);const auto target_index=undo_.size();undo_.push_back(std::move(*target));
            try{Command restore;restore.operation=Command::Operation::undo;out=execute_power(restore,true);if(undo_.size()>target_index)undo_.pop_back();}
            catch(...){if(undo_.size()>target_index)undo_.pop_back();throw;}
            out.may_have_changed=true; // pin suppression/reinstallation itself is a selected mutation
            if(out.ok){PowerSnapshot after;if(!power_capture(after,why))throw std::runtime_error("Power profile final readback unavailable");
                validate_python_power_live(saved,{id.uuid,id.slot},python_power_rows(after),false);
                if(after.board!=saved.board_mw)throw std::runtime_error("Saved board request readback differs");
                for(const auto& row:*saved.rows){if(!selected(row.policy)||(saved.current_layout_bound&&row.board))continue;const auto it=std::find_if(after.rows.begin(),after.rows.end(),[&](const auto& r){return r.policy==row.policy;});if(it==after.rows.end()||it->requested!=row.requested)throw std::runtime_error("Saved power row readback differs");}
                std::map<uint32_t,uint32_t> pins;for(size_t i=0;i<after.pin_ids.size();++i)pins.emplace(after.pin_ids[i],static_cast<uint32_t>(after.pin_values[i]));if(pins!=saved.pins)throw std::runtime_error("Saved power pins readback differs");
                out.message="Python coupled power requests and exact saved pins verified";
            }return out;
        }catch(const std::exception& e){out.message=e.what();return out;}
    }
    ActionResult fan_profile_action(const ProfileJson* document,const std::wstring& path,bool preflight=false,bool verify=false){
        ActionResult result;bool dispatched=false;try{
            if(!api_.fan_state||!api_.fan_restore||!api_.lock||!api_.unlock||api_.lock(gpu_)!=DC_OK)throw std::runtime_error("Fan request capture/restoration interface unavailable");
            struct Unlock{CoreApi& api;dc_gpu* gpu;~Unlock(){api.unlock(gpu);}}unlock{api_,gpu_};
            dc_gpu_identity id{};dc_fan_state live{};live.size=sizeof(live);if(!identity(id)||retry(api_.fan_state,gpu_,&live)!=DC_OK||!identity(id))throw std::runtime_error("Fresh fan state unavailable");
            if(!document){write_profile(path,capture_fan_profile(id,live));result.ok=true;result.message="Individual requested fan levels and policies saved";return result;}
            const auto desired=stage_fan_profile(parse_fan_profile(*document),id,live);
            dc_fan_capabilities caps{};caps.size=sizeof(caps);if(!api_.fan_caps||retry(api_.fan_caps,gpu_,&caps)!=DC_OK||!identity(id))throw std::runtime_error("Fresh fan capabilities unavailable");
            for(uint32_t i=0;i<desired.count;++i)if(desired.fans[i].manual?!caps.manual:!caps.automatic)throw std::runtime_error("Selected fan mode has no qualified writer");
            // Establish the prior requests as independently restorable before
            // allowing a mixed-policy transaction through the qualified setter.
            FanProfile prior_profile;prior_profile.slot=id.slot;prior_profile.uuid=id.uuid;auto& prior=prior_profile.requests;
            prior.size=sizeof(prior);prior.is_mapping=1;prior.count=live.count;std::memcpy(prior.source,live.source,sizeof(prior.source));
            for(uint32_t i=0;i<live.count;++i){const auto& f=live.fans[i];auto& r=prior.fans[i];r.id=f.id;r.manual=f.manual;r.level=int32_t(f.level);r.policy=f.policy;r.has_id=r.has_manual=r.has_policy=r.level_valid=1;}
            (void)stage_fan_profile(prior_profile,id,live);
            const bool same=fan_profile_matches(desired,live);
            if(verify){result.ok=same;result.message=same?"Individual fan requests verified":"Selected fan requests changed after another component";return result;}
            if(preflight||same){result.ok=true;result.message=preflight?"Individual fan profile fresh preflight passed":"Individual fan requests already match";return result;}
            before_history("fan-profile",[this]{return history_fan();});
            Undo saved{};saved.control=ControlId::fan;saved.fan=prior;saved.fan_after=desired;remember(saved);
            dc_outcome outcome{};dispatched=true;const auto status=api_.fan_restore(gpu_,&desired,&outcome);
            if(status!=DC_OK||!outcome.ok)throw std::runtime_error(outcome.message[0]?outcome.message:"Fan restoration failed; Undo retained");
            dc_fan_state after{};after.size=sizeof(after);if(!identity(id)||retry(api_.fan_state,gpu_,&after)!=DC_OK||!identity(id)||!fan_profile_matches(desired,after))throw std::runtime_error("Individual fan readback differs or is unavailable; Undo retained");
            result.ok=true;result.message="Individual fan requests applied and verified";
        }catch(const std::exception& e){result.message=e.what();}result.may_have_changed=dispatched;return result;
    }
    ProfileJson expert_limits(const ExpertProfile& profile, std::string& summary) {
        if (!rail_mode_) throw std::runtime_error("Enable Rail limits and repeat preflight.");
        std::array<RailRow, DC_RAILS_COUNT> rows{};
        const auto captured = scoped_capture(nullptr, &rows);
        std::vector<ScopedKey> keys;
        if (profile.vrel_uv) keys.push_back(ScopedKey::rail_field(0, 0));
        if (profile.alt_rel_uv) keys.push_back(ScopedKey::rail_field(0, 1));
        auto document = capture_scoped_profile(captured, keys);

        // Limits are absolute targets. Each field has its own estimated base
        // on the selected adapter, even when the targets are identical.
        std::ostringstream details;
        details.precision(9);
        details << "NVVDD estimated limits";
        for (auto& entry : document.at("entries")) {
            const auto field = entry.at("field").get<uint32_t>();
            const auto& current = rows[0].fields.at(field);
            const double target_mv = (field == 0 ? profile.vrel_uv : profile.alt_rel_uv) / 1000.0;
            int32_t raw = 0;
            if (current.stale || !current.estimated_base_mv ||
                !exact_rail_uv(target_mv - *current.estimated_base_mv, raw))
                throw std::runtime_error("A fresh NVVDD reference and an exact microvolt request are required.");
            entry["value"] = raw;
            details << (field == 0 ? " Vrel " : " Alt-rel ") << target_mv << " mV ("
                    << std::showpos << raw << std::noshowpos << " uV from reference)";
        }
        summary = details.str() + ".";
        return document;
    }
    // Resolve absolute targets under the same lock as whole-profile preflight.
    // Repeat on Apply, comparing the exact plan with the one the user reviewed.
    ProfileJson expert_document(const ExpertRequest& request, std::string& summary) {
        auto data = std::make_unique<LiveData>();
        if (!identity(data->identity) || !request.matches(data->identity))
            throw std::runtime_error("Expert profile target changed or Device ID mismatch. Load the profile again.");
        bool xoc = false;
        if (!effective_xoc(xoc) || xoc != request.profile.xoc)
            throw std::runtime_error("Set XOC to the mode shown in the profile, then run preflight again.");
        std::string limit_summary;
        std::optional<ProfileJson> limits_document;
        if (request.profile.changes_rails()) {
            limits_document = expert_limits(request.profile, limit_summary);
            if (request.profile.rail_only) {
                summary = limit_summary;
                return std::move(*limits_document);
            }
        } else {
            // Stock is a prerequisite. Never write an offset, assume missing
            // telemetry is zero, or treat a captured limit as a factory value.
            read_advanced(true);
            for (const auto& row : last_.advanced_controls)
                if (row.id.kind != AdvancedKind::clock_domain && row.state.current && *row.state.current != 0)
                    throw std::runtime_error("A nonzero voltage offset was detected. Restore stock rails before using this profile.");
        }
        dc_capabilities caps{};
        caps.size = sizeof(caps);
        if (retry(api_.capabilities, gpu_, &caps) != DC_OK || !(caps.present & DC_C_MEM_DIV) ||
            !caps.mem_div || !caps.mem_clock_count || caps.mem_clock_count > std::size(caps.mem_clocks))
            throw std::runtime_error("Memory clock table or divisor unavailable. Retry preflight.");
        data->memory_divisor = caps.mem_div;
        data->timing_top_memory_mhz = *std::max_element(caps.mem_clocks, caps.mem_clocks + caps.mem_clock_count);
        if (request.profile.fan == ExpertProfile::Fan::maximum) {
            dc_fan_capabilities fan{};
            fan.size = sizeof(fan);
            if (retry(api_.fan_caps, gpu_, &fan) != DC_OK || !fan.manual || fan.min > fan.max || !fan.max || fan.max > 100)
                throw std::runtime_error("Maximum manual fan request unavailable. Retry preflight.");
            data->controls[index(ControlId::fan)].high = fan.max;
        }
        dc_vf_delta_snapshot deltas{};
        dc_request_envelopes limits{};
        limits.size = sizeof(limits);
        int32_t measured = 0;
        std::string why;
        if (!curve_table(deltas, data->curve, why, &data->curve_layout) ||
            retry(api_.clock_step, gpu_, &data->curve_step_khz, &measured) != DC_OK ||
            retry(api_.max_rise, gpu_, &data->curve_model_max_rise_khz) != DC_OK ||
            retry(api_.envelopes, &limits) != DC_OK)
            throw std::runtime_error("Fresh V/F curve or planning bounds unavailable. Retry preflight. " + why);
        data->connected = true;
        data->curve_freq_div = deltas.freq_div;
        data->curve_max_abs_delta_khz = limits.max_abs_delta_khz;
        auto tuning = plan_expert_tuning(request.profile, *data, api_.planner, summary);
        if (!limits_document) return tuning;
        summary += " " + limit_summary;
        return compose_profiles({{"NVVDD limits", std::move(*limits_document)}, {"Tuning", std::move(tuning)}});
    }
    ActionResult catalog_action(const Command& cmd) {
        ActionResult result;const bool preflight=cmd.operation==Command::Operation::preflight_catalog_profile;
        if(!cmd.catalog_profile && !(cmd.expert && preflight)){result.message="No staged catalog document";return result;}
        if(catalog_grouping_){result.message="A catalog transaction is already active";return result;}
        struct ClearControllerPlan { std::optional<I2cProfilePlan>& plan; ~ClearControllerPlan(){plan.reset();} } clear_controller{catalog_i2c_plan_};
        if(!api_.lock||!api_.unlock||api_.lock(gpu_)!=DC_OK){result.message="Could not lock GPU for whole profile preflight";return result;}
        struct Unlock{CoreApi& api;dc_gpu* gpu;~Unlock(){api.unlock(gpu);}}unlock{api_,gpu_};
        size_t aggregate_index=0;bool grouped=false,whole_preflight=false,annotation_failed=false;
        std::shared_ptr<const PolicyAnnotationPlan> annotation;std::string annotation_message;
        std::optional<PowerSnapshot> original_power;bool power_recorded=false;
        std::function<bool(Undo&,bool&)> prune_power=[&](Undo& item,bool& found){
            if(item.control==ControlId::power){found=true;return false;}
            for(auto it=item.group.begin();it!=item.group.end();)if(!prune_power(*it,found))it=item.group.erase(it);else ++it;
            return item.control!=ControlId::count||!item.group.empty()||item.curve_entry||item.advanced_entry||item.rail_entry||item.catalog_timing||item.catalog_icx||item.catalog_i2c||item.catalog_integral||item.catalog_voltage_policy||item.catalog_voltage_tables||item.catalog_voltage_limits||item.catalog_power_saving||item.catalog_clock_gating;
        };
        auto fold=[&]{if(!grouped)return;while(undo_.size()>aggregate_index+1){auto child=std::move(undo_[aggregate_index+1]);undo_.erase(undo_.begin()+aggregate_index+1);bool power_found=false;const bool keep=prune_power(child,power_found);
                if(power_found&&!power_recorded&&original_power){auto power=std::make_unique<Undo>();power->control=ControlId::power;power->power=*original_power;undo_[aggregate_index].group.push_back(std::move(*power));power_recorded=true;}
                if(keep)undo_[aggregate_index].group.push_back(std::move(child));}};
        auto finish=[&]{fold();
            if(grouped&&!undo_[aggregate_index].group.empty())result.may_have_changed=true;
            if(whole_preflight&&!preflight&&annotation){
                try{result.annotation_effect=qualify_policy_annotation_effect(annotation,PolicyAnnotationPhase::apply,annotation_capture());
                    if(grouped)undo_[aggregate_index].annotation=annotation;
                    annotation_message="; qualified power labels queued for UI commit";
                }catch(const std::exception& e){annotation_failed=true;annotation_message=std::string("; power labels not queued: ")+e.what();}
            }
            if(grouped&&undo_[aggregate_index].group.empty()&&!undo_[aggregate_index].annotation){undo_.erase(undo_.begin()+aggregate_index);grouped=false;}catalog_grouping_=false;catalog_memory_guard_=false;catalog_i2c_plan_.reset();if(voltage_policy_)last_.voltage_policies=std::make_shared<VoltagePolicyData>(voltage_policy_->state());if(power_integral_)last_.power_integral=std::make_shared<PowerIntegralData>(power_integral_->data());if(voltage_tables_)last_.voltage_tables=std::make_shared<VoltageTablesData>(voltage_tables_->state());if(voltage_limits_)last_.voltage_limits=std::make_shared<VoltageLimitsData>(voltage_limits_->state());if(power_saving_)last_.power_saving=std::make_shared<PowerSavingData>(power_saving_->state());if(clock_gating_)last_.clock_gating=std::make_shared<ClockGatingData>(clock_gating_->state());};
        try{
            auto document = cmd.catalog_profile;
            std::string expert_summary;
            if (cmd.expert) {
                auto fresh = expert_document(*cmd.expert, expert_summary);
                if (!preflight && *document != fresh)
                    throw std::runtime_error("The GPU plan changed. Review a new preflight before applying.");
                document = std::make_shared<const ProfileJson>(std::move(fresh));
            } else document = std::make_shared<const ProfileJson>(follow_card(*document, last_.identity.uuid, last_.identity.slot));
            const auto loaded=flatten_profile_collection(*document);std::vector<ProfileComponent> components;std::vector<CatalogPrepared> plans;
            for(const auto& component:loaded){if(is_python_full_profile(component.document)){auto expanded=expand_full_tune(component);components.insert(components.end(),expanded.begin(),expanded.end());}else components.push_back(component);}
            bool has_controller=false,has_icx=false;
            for(const auto& component:components){const auto info=inspect_profile(component.document);if(!info.valid)throw std::runtime_error(info.error);
                has_controller=has_controller||std::find(info.targets.begin(),info.targets.end(),"i2c:controller")!=info.targets.end();
                has_icx=has_icx||info.scope==ProfileScope::icx;}
            if(has_icx&&has_controller)throw std::runtime_error("iCX and a second controller cannot share one catalog ownership lifecycle");
            const bool has_voltage_controller=has_controller||has_icx;
            if(has_voltage_controller){
                // Validate whole documents before splitting their voltage and
                // clock/power requests. No subset may hide a malformed field.
                for(auto& component:components){const auto info=inspect_profile(component.document);ActionResult checked;checked.ok=true;
                    if(info.scope==ProfileScope::python_tuning){dc_gpu_identity id{};if(!identity(id))throw std::runtime_error("Profile identity changed");component.document=import_python_tuning(component.document,id);}
                    if(info.scope==ProfileScope::daily||info.scope==ProfileScope::python_tuning)checked=profile_action(cmd,&component.document,true);
                    else if(info.scope==ProfileScope::scoped)checked=scoped_action(cmd,&component.document,true);
                    if(!checked.ok)throw std::runtime_error(component.name+": "+checked.message);
                }
                components=split_controller_dependencies(components);
            }
            // Recheck semantic overlaps after the legacy source has been bound
            // to current units. Expansion is read-only and precedes all writes.
            (void)compose_profiles(components);
            bool timing=false,memory=false,has_power=false,full_power=false;std::vector<uint32_t> selected_policies;
            for(const auto& component:components){const auto info=inspect_profile(component.document);if(!info.valid)throw std::runtime_error(info.error);
                timing=timing||info.scope==ProfileScope::timing||info.scope==ProfileScope::legacy_timing;for(const auto& target:info.targets)memory=memory||target=="clock:memory"||target=="clock:domain:2";
                for(const auto& target:info.targets)if(target.compare(0,6,"power:")==0){has_power=true;if(target=="power:*")full_power=true;else if(target.compare(0,13,"power:policy:")==0)selected_policies.push_back(static_cast<uint32_t>(std::stoul(target.substr(13))));}
                if(has_icx&&(info.scope==ProfileScope::timing||info.scope==ProfileScope::legacy_timing))
                    throw std::runtime_error("The retained iCX floor clamp cannot compose with a timing profile that requires a qualified memory operating band");
            }
            const bool timing_memory=timing&&memory;const bool freeze_memory=timing_memory||has_voltage_controller;
            const bool hardware=std::any_of(components.begin(),components.end(),[](const auto& p){return !annotation_only(p.document);});
            if(hardware&&i2c_session_&&i2c_session_->holds_clock())throw std::runtime_error("Release the owned I2C request and clock clamp before other catalog tuning");
            // Board power, policies, fan and memory keep the hold; anything else needs it released first.
            if(hardware&&hold_owned())for(const auto& component:components){if(annotation_only(component.document))continue;const auto info=inspect_profile(component.document);
                const auto gated=std::find_if(info.targets.begin(),info.targets.end(),[](const std::string& t){return !hold_compatible_target(t);});
                if(gated!=info.targets.end())throw std::runtime_error("Release the owned V/F hold before applying this profile; it includes "+*gated);}
            // Coalesce disjoint feedback bounds and VF flags before whole
            // preflight. A lower-only file may rely on another file's upper.
            std::vector<PowerIntegralRequest> integral_requests;std::optional<PowerIntegralData> integral_data;
            std::optional<VoltagePolicyRequest> admission_request,vf_request;
            std::vector<VoltageTableRequest> table_requests,offset_requests;
            std::vector<VoltageLimitRequest> limit_requests;std::shared_ptr<const VoltageLimitsData> limit_data;
            std::vector<PowerSavingRequest> saving_requests;std::shared_ptr<const PowerSavingData> saving_data;
            std::vector<ClockGatingRequest> gating_requests;std::shared_ptr<const ClockGatingData> gating_data;
            // Validate every component against fresh state before opening an
            // Undo group or dispatching any selected write.
            for(const auto& component:components){CatalogPrepared plan;plan.name=component.name;plan.document=component.document;plan.scope=inspect_profile(plan.document).scope;ActionResult checked;
                if(plan.scope==ProfileScope::power_saving){
                    if(!power_saving_)throw std::runtime_error("Power saving service unavailable");
                    if(!saving_data)saving_data=std::make_shared<PowerSavingData>(power_saving_->read(31));
                    const auto requests=stage_power_saving_profile(plan.document,*saving_data);
                    saving_requests.insert(saving_requests.end(),requests.begin(),requests.end());continue;
                }
                if(plan.scope==ProfileScope::clock_gating){
                    if(!clock_gating_)throw std::runtime_error("Clock gating service unavailable");
                    if(!gating_data)gating_data=std::make_shared<ClockGatingData>(clock_gating_->read(15));
                    const auto requests=stage_clock_gating_profile(plan.document,*gating_data);
                    gating_requests.insert(gating_requests.end(),requests.begin(),requests.end());continue;
                }
                if(plan.scope==ProfileScope::voltage_tables){
                    if(!voltage_tables_)throw std::runtime_error("Voltage request service unavailable");
                    const bool offsets=plan.document.value("format",ProfileJson())=="druta-native-voltage-offsets"||plan.document.value("scope",ProfileJson())=="voltage_offsets";
                    const auto fresh=std::make_shared<VoltageTablesData>(voltage_tables_->read(offsets?2u:1u));
                    const auto requests=offsets?stage_voltage_offsets_profile(plan.document,*fresh):stage_voltage_tables_profile(plan.document,*fresh);
                    auto& selected=offsets?offset_requests:table_requests;selected.insert(selected.end(),requests.begin(),requests.end());continue;
                }
                if(plan.scope==ProfileScope::voltage_limits){
                    if(!voltage_limits_)throw std::runtime_error("Voltage definitions/device delay service unavailable");
                    if(!limit_data)limit_data=std::make_shared<VoltageLimitsData>(voltage_limits_->read());
                    const auto requests=stage_voltage_limits_profile(plan.document,*limit_data);
                    limit_requests.insert(limit_requests.end(),requests.begin(),requests.end());continue;
                }
                if(plan.scope==ProfileScope::power_integral){
                    if(!power_integral_)throw std::runtime_error("Power feedback service unavailable");
                    if(!integral_data)integral_data=power_integral_->read();
                    const auto requests=stage_power_integral_profile(plan.document,*integral_data,false);
                    integral_requests.insert(integral_requests.end(),requests.begin(),requests.end());continue;
                }
                if(plan.scope==ProfileScope::voltage_policy){
                    if(!voltage_policy_)throw std::runtime_error("Voltage policy service unavailable");
                    const auto parsed=validate_voltage_policy_profile(plan.document);
                    const auto request=stage_voltage_policy_profile(plan.document,voltage_policy_->read(parsed.request.selection));
                    auto& selected=request.selection==voltage_admission?admission_request:vf_request;
                    if(!selected)selected=request;else{selected->selection|=request.selection;selected->values|=request.values;selected->expected=selected->expected.value_or(0)|request.expected.value_or(0);}continue;
                }
                if(plan.scope==ProfileScope::python_full_tune){
                    const auto selected=describe_python_full_profile(plan.document).targets;
                    if(selected==std::vector<std::string>{"annotation:power"}){
                        if(!cmd.annotation_snapshot)throw std::runtime_error("Immutable UI annotation snapshot unavailable; submit the profile again");
                        annotation=prepare_policy_annotation_profile(plan.document,annotation_capture(),*cmd.annotation_snapshot);continue;
                    }
                    if(selected==std::vector<std::string>{"power:*"}){plan.power=full_power_profile(plan.document);plan.scope=ProfileScope::python_power;checked=catalog_power_action(*plan.power,true);}
                    else if(selected==std::vector<std::string>{"clock:core"}){plan.scope=ProfileScope::curve;plan.curve=catalog_curve_command(plan.document);checked=curve_action(*plan.curve,false,true);}
                    else if(selected==std::vector<std::string>{"i2c:controller"}){if(!i2c_session_)throw std::runtime_error("I2C session unavailable");plan.i2c.emplace();checked=i2c_session_->preflight_i2c_profile(python_full_source(plan.document).at("i2c"),*plan.i2c);last_.i2c=i2c_session_->data();}
                    else throw std::runtime_error("Unexpected unexpanded full-tune target");
                }
                else if(plan.scope==ProfileScope::daily||plan.scope==ProfileScope::python_tuning)checked=profile_action(cmd,&plan.document,true);
                else if(plan.scope==ProfileScope::scoped)checked=scoped_action(cmd,&plan.document,true);
                else if(plan.scope==ProfileScope::python_rails){plan.document=import_python_rail_profile(plan.document,scoped_capture(),{},true);plan.scope=ProfileScope::scoped;checked=scoped_action(cmd,&plan.document,true);}
                else if(plan.scope==ProfileScope::curve){plan.curve=catalog_curve_command(plan.document);checked=curve_action(*plan.curve,false,true);}
                else if(plan.scope==ProfileScope::python_power){plan.power=parse_python_power_profile(plan.document);checked=catalog_power_action(*plan.power,true);}
                else if(plan.scope==ProfileScope::icx){if(!i2c_session_)throw std::runtime_error("I2C session unavailable");plan.icx.emplace();checked=i2c_session_->preflight_icx_profile(plan.document,*plan.icx);last_.i2c=i2c_session_->data();}
                else if(plan.scope==ProfileScope::fan)checked=fan_profile_action(&plan.document,{},true);
                else if(plan.scope==ProfileScope::timing||plan.scope==ProfileScope::legacy_timing){
                    if(!timings_)throw std::runtime_error("Select a qualified timing helper first");
                    dc_gpu_identity id{};const auto fresh=timings_->capture();if(!identity(id))throw std::runtime_error("Timing identity changed");
                    if(plan.scope==ProfileScope::legacy_timing){plan.document=normalize_timing_profile(plan.document,id,fresh);plan.scope=ProfileScope::timing;}
                    const auto requests=validate_timing_profile(plan.document,id,fresh);plan.timing=timings_->preview(requests);checked.ok=plan.timing->ok;checked.message=plan.timing->message;
                }else throw std::runtime_error("No typed catalog executor for "+std::string(profile_scope_name(plan.scope)));
                if(!checked.ok)throw std::runtime_error(component.name+": "+checked.message);
                if(plan.i2c && components.size()!=1 && i2c_session_->data().needs_clock_clamp)
                    throw std::runtime_error("This controller profile owns a clock clamp and requires separate application");
                if(freeze_memory)plan.memory_originals=catalog_memory_originals(plan.document);plans.push_back(std::move(plan));
            }
            if(!integral_requests.empty()){
                CatalogPrepared plan;plan.scope=ProfileScope::power_integral;plan.name="Selected power feedback bounds";
                plan.integral=power_integral_->preview(integral_requests);last_.power_integral=std::make_shared<PowerIntegralData>(power_integral_->data());
                if(!plan.integral->ok)throw std::runtime_error(plan.integral->message);plans.push_back(std::move(plan));
            }
            for(const auto& selected:{admission_request,vf_request})if(selected){
                const auto checked=voltage_policy_->preview(*selected);last_.voltage_policies=std::make_shared<VoltagePolicyData>(voltage_policy_->state());
                if(!checked.ok)throw std::runtime_error(checked.message);CatalogPrepared plan;plan.scope=ProfileScope::voltage_policy;plan.name=selected->selection==1?"Voltage admission":"Selected VF flags";plan.voltage_policy=selected;plans.push_back(std::move(plan));
            }
            for(const bool offsets:{false,true}){const auto& selected=offsets?offset_requests:table_requests;if(selected.empty())continue;
                CatalogPrepared plan;plan.scope=ProfileScope::voltage_tables;plan.name=offsets?"Selected installed policy offsets":"Selected voltage requests";
                const auto projected=!offsets&&admission_request&&(admission_request->values&voltage_admission)?std::optional<bool>(true):std::nullopt;
                plan.voltage_tables=voltage_tables_->preview(selected,projected);
                if(!plan.voltage_tables->ok)throw std::runtime_error(plan.voltage_tables->message);plans.push_back(std::move(plan));
            }
            if(!limit_requests.empty()){
                CatalogPrepared plan;plan.scope=ProfileScope::voltage_limits;plan.name="Selected voltage definitions / device delays";
                plan.voltage_limits=voltage_limits_->preview(limit_requests);
                if(!plan.voltage_limits->ok)throw std::runtime_error(plan.voltage_limits->message);plans.push_back(std::move(plan));
            }
            if(!saving_requests.empty()){
                CatalogPrepared plan;plan.scope=ProfileScope::power_saving;plan.name="Selected power saving requests";
                plan.power_saving=power_saving_->preview(saving_requests);
                if(!plan.power_saving->ok)throw std::runtime_error(plan.power_saving->message);plans.push_back(std::move(plan));
            }
            if(!gating_requests.empty()){
                CatalogPrepared plan;plan.scope=ProfileScope::clock_gating;plan.name="Selected clock gating requests";
                plan.clock_gating=clock_gating_->preview(gating_requests);
                if(!plan.clock_gating->ok)throw std::runtime_error(plan.clock_gating->message);plans.push_back(std::move(plan));
            }
            if(has_power){PowerSnapshot capture;std::string why;if(!power_capture(capture,why,!full_power && selected_policies.empty()))throw std::runtime_error("Original coupled power Undo capture unavailable: "+why);
                // An unpinned derived named current is left out; Undo's board request derives it again.
                if(full_power)for(const auto& row:capture.rows)if(!row.board&&(row.writable||row.named_current)&&(!derived_named(row)||pinned_policy(capture,row.policy)))selected_policies.push_back(row.policy);
                if(full_power)selected_policies.insert(selected_policies.end(),capture.pin_ids.begin(),capture.pin_ids.end());
                std::sort(selected_policies.begin(),selected_policies.end());selected_policies.erase(std::unique(selected_policies.begin(),selected_policies.end()),selected_policies.end());
                for(const auto id:selected_policies){const auto row=std::find_if(capture.rows.begin(),capture.rows.end(),[&](const auto& r){return r.policy==id;});
                    if(row==capture.rows.end()||row->board||!row->consistent||!(row->writable||row->named_current)||(row->unit!=0&&row->unit!=1)||row->requested<row->minimum||row->requested>row->maximum)throw std::runtime_error("Selected original power policy cannot be restored through its qualified setter");}
                capture.selected_policies=selected_policies;capture.guard_unselected_pins=true;original_power=std::move(capture);
            }
            whole_preflight=true;
            std::vector<uint32_t> derived_left;for(const auto& plan:plans)if(plan.power)derived_left.insert(derived_left.end(),plan.power->derived_currents_left.begin(),plan.power->derived_currents_left.end());
            const std::string derived_note=derived_left.empty()?std::string():"; "+policy_names(derived_left)+" left as derived by the driver from the board request";
            if(preflight){
                result.ok=true;
                if (cmd.expert) {
                    result.captured_profile = document;
                    result.message = "Preflight passed. " + expert_summary;
                } else result.message="Whole profile fresh preflight passed for "+std::to_string(plans.size()+(annotation?1:0))+" components; Apply remains explicit"+derived_note;
                finish();return result;
            }
            // Board writes may move peers. Apply explicit selected policy rows
            // afterward, independent of input file order. All power Undo uses
            // the single pre-transaction capture, never intermediate snapshots.
            std::stable_sort(plans.begin(),plans.end(),[&](const auto& a,const auto& b){const auto rank=[&](const auto& p){
                // Preserve the released voltage-before-clocks dependency order.
                // Qualified controller profiles here acquire no clock hold.
                if(p.i2c)return -6;
                // iCX retains its floor clamp. Complete ordinary requests first;
                // final readback must still qualify them under that clamp.
                if(p.scope==ProfileScope::icx)return 50;
                if(p.voltage_policy&&p.voltage_policy->selection==voltage_admission)return p.voltage_policy->values?-10:40;
                if(cmd.expert && p.scope==ProfileScope::scoped)return -8;
                if(has_voltage_controller){const auto dependency=inspect_profile(p.document);
                    for(const auto& t:dependency.targets)if(t.compare(0,5,"rail:")==0||t=="voltage:nvvdd-offset"||t.rfind("voltage:msvdd-offset:",0)==0)return -8;}
                if(timing_memory&&p.scope==ProfileScope::timing)return -5;
                if(p.scope==ProfileScope::curve)return 30;const auto info=inspect_profile(p.document);
                if(timing_memory)for(const auto& t:info.targets)if(t=="clock:memory"||t=="clock:domain:2")return 25;
                for(const auto& t:info.targets)if(t=="power:board")return 0;
                for(const auto& t:info.targets)if(t.compare(0,13,"power:policy:")==0)return 20;return 10;};return rank(a)<rank(b);});
            const bool full_origin=std::any_of(loaded.begin(),loaded.end(),[](const auto& c){return is_python_full_profile(c.document);});
            HistoryScope history(*this,"load-profile",[this,&loaded,&cmd,full_origin]{return full_origin?capture_full_document(cmd):history_components(loaded);},!full_origin||cmd.unattended);
            // Capture selected timing history before entering the helper commit pin.
            if(std::any_of(plans.begin(),plans.end(),[](const auto& p){return p.timing&&!p.timing->no_change;})){ensure_timing_backup(false);before_history("load-profile",[]{return ProfileJson();});}
            auto aggregate=std::make_unique<Undo>();aggregate->control=ControlId::count;aggregate->timing_memory_group=timing_memory;remember(*aggregate);aggregate_index=undo_.size()-1;grouped=true;catalog_grouping_=true;catalog_memory_guard_=freeze_memory;
            for(auto& plan:plans){ActionResult action;
                if(catalog_i2c_plan_){const auto verified=i2c_session_->verify_i2c_profile(*catalog_i2c_plan_);last_.i2c=i2c_session_->data();
                    if(!verified.ok)throw std::runtime_error("Controller request changed before dependent profile component: "+verified.message);}
                if(freeze_memory&&!plan.memory_originals.empty())verify_catalog_memory_originals(plan.memory_originals);
                if(plan.scope==ProfileScope::daily||plan.scope==ProfileScope::python_tuning)action=profile_action(cmd,&plan.document,false,false,freeze_memory?&plan.memory_originals:nullptr);
                else if(plan.scope==ProfileScope::scoped)action=scoped_action(cmd,&plan.document);
                else if(plan.scope==ProfileScope::curve){auto fresh=is_python_full_profile(plan.document)?*plan.curve:catalog_curve_command(plan.document);if(fresh.curve_deltas.empty()){action.ok=true;action.message="Curve already matches";}else action=curve_action(fresh,false);}
                else if(plan.scope==ProfileScope::python_power)action=catalog_power_action(*plan.power,false);
                else if(plan.scope==ProfileScope::fan)action=fan_profile_action(&plan.document,{});
                else if(plan.scope==ProfileScope::power_saving){
                    // The service marks a request uncertain before it calls the journal, too late for a snapshot.
                    if(plan.power_saving->changes)before_history("load-profile",[]{return ProfileJson();});
                    std::optional<size_t> entry;const auto journal=[&](const PowerSavingReceipt& receipt){before_history("load-profile",[]{return ProfileJson();});if(!entry){auto saved=std::make_unique<Undo>();saved->control=ControlId::count;saved->catalog_power_saving=receipt;remember(*saved);entry=undo_.size()-1;}else undo_[*entry].catalog_power_saving=receipt;};
                    const auto applied=power_saving_->apply_profile(*plan.power_saving,journal);action.ok=applied.ok;action.may_have_changed=applied.may_have_changed;action.message=applied.message;
                    if(entry&&!applied.may_have_changed)undo_.erase(undo_.begin()+*entry);
                }
                else if(plan.scope==ProfileScope::clock_gating){
                    if(plan.clock_gating->changes)before_history("load-profile",[]{return ProfileJson();}); // as for power saving
                    std::optional<size_t> entry;const auto journal=[&](const ClockGatingReceipt& receipt){before_history("load-profile",[]{return ProfileJson();});if(!entry){auto saved=std::make_unique<Undo>();saved->control=ControlId::count;saved->catalog_clock_gating=receipt;remember(*saved);entry=undo_.size()-1;}else undo_[*entry].catalog_clock_gating=receipt;};
                    const auto applied=clock_gating_->apply_profile(*plan.clock_gating,journal);action.ok=applied.ok;action.may_have_changed=applied.may_have_changed;action.message=applied.message;
                    if(entry&&!applied.may_have_changed)undo_.erase(undo_.begin()+*entry);
                }
                else if(plan.scope==ProfileScope::voltage_tables){
                    std::optional<size_t> entry;const auto journal=[&](const VoltageTablesReceipt& receipt){before_history("load-profile",[]{return ProfileJson();});if(!entry){auto saved=std::make_unique<Undo>();saved->control=ControlId::count;saved->catalog_voltage_tables=receipt;remember(*saved);entry=undo_.size()-1;}else undo_[*entry].catalog_voltage_tables=receipt;};
                    const auto applied=voltage_tables_->apply_profile(*plan.voltage_tables,journal);action.ok=applied.ok;action.may_have_changed=applied.may_have_changed;action.message=applied.message;
                    if(entry&&!applied.may_have_changed)undo_.erase(undo_.begin()+*entry);
                }
                else if(plan.scope==ProfileScope::voltage_limits){
                    std::optional<size_t> entry;const auto journal=[&](const VoltageLimitsReceipt& receipt){before_history("load-profile",[]{return ProfileJson();});if(!entry){auto saved=std::make_unique<Undo>();saved->control=ControlId::count;saved->catalog_voltage_limits=receipt;remember(*saved);entry=undo_.size()-1;}else undo_[*entry].catalog_voltage_limits=receipt;};
                    const auto applied=voltage_limits_->apply_profile(*plan.voltage_limits,journal);action.ok=applied.ok;action.may_have_changed=applied.may_have_changed;action.message=applied.message;
                    if(entry&&!applied.may_have_changed)undo_.erase(undo_.begin()+*entry);
                }
                else if(plan.scope==ProfileScope::power_integral){
                    if(plan.integral->changes())before_history("load-profile",[]{return ProfileJson();}); // as for power saving
                    std::optional<size_t> entry;const auto journal=[&](const PowerIntegralPlan& receipt){before_history("load-profile",[]{return ProfileJson();});if(!entry){auto saved=std::make_unique<Undo>();saved->control=ControlId::count;saved->catalog_integral=std::make_shared<const PowerIntegralPlan>(receipt);remember(*saved);entry=undo_.size()-1;}else undo_[*entry].catalog_integral=std::make_shared<const PowerIntegralPlan>(receipt);};
                    const auto applied=power_integral_->apply(plan.integral->requests,journal);action.ok=applied.ok;action.may_have_changed=applied.may_have_changed;action.message=applied.message;
                    if(entry&&!applied.may_have_changed)undo_.erase(undo_.begin()+*entry);last_.power_integral=std::make_shared<PowerIntegralData>(power_integral_->data());
                }
                else if(plan.scope==ProfileScope::voltage_policy){
                    std::optional<size_t> entry;const auto journal=[&](const VoltagePolicyReceipt& receipt){before_history("load-profile",[]{return ProfileJson();});auto saved=std::make_unique<Undo>();saved->control=ControlId::count;saved->catalog_voltage_policy=receipt;remember(*saved);entry=undo_.size()-1;};
                    const auto applied=voltage_policy_->apply_profile(*plan.voltage_policy,journal);action.ok=applied.ok;action.may_have_changed=applied.may_have_changed;action.message=applied.message;
                    if(entry&&!applied.may_have_changed)undo_.erase(undo_.begin()+*entry);last_.voltage_policies=std::make_shared<VoltagePolicyData>(voltage_policy_->state());
                }
                else if(plan.i2c){
                    std::optional<size_t> entry;const auto journal=[&](const I2cProfileReceipt& receipt){before_history("load-profile",[]{return ProfileJson();});auto saved=std::make_unique<Undo>();saved->control=ControlId::count;saved->catalog_i2c=receipt;remember(*saved);entry=undo_.size()-1;};
                    action=i2c_session_->apply_i2c_profile(*plan.i2c,journal);last_.i2c=i2c_session_->data();if(entry&&!action.may_have_changed)undo_.erase(undo_.begin()+*entry);
                    if(action.ok)catalog_i2c_plan_=plan.i2c;
                }
                else if(plan.scope==ProfileScope::icx){
                    std::optional<size_t> entry;const auto journal=[&](const IcxProfileReceipt& receipt){before_history("load-profile",[]{return ProfileJson();});if(!entry){auto saved=std::make_unique<Undo>();saved->control=ControlId::count;saved->catalog_icx=receipt;remember(*saved);entry=undo_.size()-1;}else undo_[*entry].catalog_icx=receipt;};
                    action=i2c_session_->apply_icx_profile(*plan.icx,journal);last_.i2c=i2c_session_->data();if(entry&&!action.may_have_changed)undo_.erase(undo_.begin()+*entry);
                }
                else if(plan.scope==ProfileScope::timing){
                    std::optional<size_t> entry;const auto before=[&](const TimingBatchPlan& saved){TimingHistoryScope pinned(*this);ensure_timing_backup(true);before_history("load-profile",[]{return ProfileJson();});if(!entry){auto u=std::make_unique<Undo>();u->control=ControlId::count;u->catalog_timing=saved;remember(*u);entry=undo_.size()-1;}else undo_[*entry].catalog_timing=saved;};
                    const auto applied=timings_->apply(*plan.timing,before);action.ok=applied.ok;action.may_have_changed=applied.may_have_changed;action.message=applied.message;
                    if(entry){if(applied.undo)undo_[*entry].catalog_timing=applied.undo;else if(!applied.may_have_changed)undo_.erase(undo_.begin()+*entry);}
                    note_timing_edit(applied.undo);
                    timing_data_.snapshot=timings_->capture();++timing_data_.capture_revision;timing_data_.message=action.message;timing_data_.message_ok=action.ok;
                    timing_data_.message_source=TimingViewData::Source::other;timing_data_.capture_note.clear();last_.timings=std::make_shared<TimingViewData>(timing_data_);
                }
                result.may_have_changed=result.may_have_changed||action.may_have_changed;fold();
                if(!action.ok)throw std::runtime_error(plan.name+": "+action.message);
            }
            // A later writer can affect an earlier selected field. Verify the
            // complete desired composition again, not only each local write.
            for(auto& plan:plans){ActionResult verified;
                if(timing_memory&&plan.scope==ProfileScope::timing)continue;
                if(plan.scope==ProfileScope::daily||plan.scope==ProfileScope::python_tuning)verified=profile_action(cmd,&plan.document,true,true);
                else if(plan.scope==ProfileScope::scoped)verified=scoped_action(cmd,&plan.document,true,true);
                else if(plan.scope==ProfileScope::python_power)verified=catalog_power_action(*plan.power,true,true);
                else if(plan.scope==ProfileScope::fan)verified=fan_profile_action(&plan.document,{},true,true);
                else if(plan.scope==ProfileScope::power_saving){const auto checked=power_saving_->verify(*plan.power_saving);verified.ok=checked.ok;verified.message=checked.message;}
                else if(plan.scope==ProfileScope::clock_gating){const auto checked=clock_gating_->verify(*plan.clock_gating);verified.ok=checked.ok;verified.message=checked.message;}
                else if(plan.scope==ProfileScope::voltage_tables){const auto checked=voltage_tables_->verify(*plan.voltage_tables);verified.ok=checked.ok;verified.message=checked.message;}
                else if(plan.scope==ProfileScope::voltage_limits){const auto checked=voltage_limits_->verify(*plan.voltage_limits);verified.ok=checked.ok;verified.message=checked.message;}
                else if(plan.scope==ProfileScope::power_integral){const auto checked=power_integral_->verify(*plan.integral);verified.ok=checked.ok;verified.message=checked.message;last_.power_integral=std::make_shared<PowerIntegralData>(power_integral_->data());}
                else if(plan.scope==ProfileScope::voltage_policy){auto expected=*plan.voltage_policy;expected.expected=expected.values;const auto checked=voltage_policy_->preview(expected);verified.ok=checked.ok;verified.message=checked.message;last_.voltage_policies=std::make_shared<VoltagePolicyData>(voltage_policy_->state());}
                else if(plan.scope==ProfileScope::curve){const auto current=catalog_curve_command(plan.document);verified.ok=true;if(is_python_full_profile(plan.document))verified.ok=current.expected_curve_freq_div==plan.curve->expected_curve_freq_div&&same_curve_mapping(plan.curve->expected_curve,current.expected_curve,current.expected_curve_freq_div)&&same_curve_layout(*plan.curve->expected_curve_layout,*current.expected_curve_layout);for(const auto& d:current.curve_deltas){const auto p=std::find_if(current.expected_curve.begin(),current.expected_curve.end(),[&](const auto& x){return x.idx==d.idx;});if(p==current.expected_curve.end()||p->delta_khz!=d.delta_khz)verified.ok=false;}verified.message="Final selected curve deltas or qualified geometry differ";}
                else if(plan.scope==ProfileScope::timing){dc_gpu_identity id{};const auto fresh=timings_->capture();if(!identity(id))throw std::runtime_error("Final timing identity changed");const auto requests=validate_timing_profile(plan.document,id,fresh);const auto comparison=timings_->preview(requests);verified.ok=comparison.ok&&comparison.no_change;verified.message="Final selected timing fields differ or are stale";}
                else if(plan.i2c){verified=i2c_session_->verify_i2c_profile(*plan.i2c);last_.i2c=i2c_session_->data();}
                else if(plan.scope==ProfileScope::icx){verified=i2c_session_->verify_icx_profile(*plan.icx);last_.i2c=i2c_session_->data();}
                if(!verified.ok)throw std::runtime_error(plan.name+": final composition verification failed: "+verified.message);
            }
            if(timing_memory)for(const auto& plan:plans)if(plan.scope==ProfileScope::timing){const auto verified=verify_catalog_timing(*plan.timing);if(!verified.ok)throw std::runtime_error(plan.name+": final composition verification failed: "+verified.message);}
            finish();result.ok=!annotation_failed;result.message=std::string(plans.empty()?"Power-label profile processed; ":"Composed profile hardware requests verified; ")+std::string(grouped?"one grouped Undo retained":"all selected requests already matched")+derived_note+annotation_message;return result;
        }catch(const std::exception& e){finish();result.message=std::string("Catalog profile failed: ")+e.what()+(result.may_have_changed?"; grouped Undo retains issued or uncertain requests":"; no selected hardware writes issued")+annotation_message;return result;}
    }

    // Undo of a request another tool left between two clock steps ends on the step below it.
    bool core_restored(int32_t saved, const dc_offset_range& range) {
        uint32_t grid = 0; int32_t measured = 0;
        return range.current == saved || (api_.clock_step && retry(api_.clock_step, gpu_, &grid, &measured) == DC_OK && grid &&
            range.current == core_bin(saved, grid, range.low));
    }
    bool verify_profile_undo(const Undo& saved) {
        dc_gpu_identity id{};if(!identity(id))return false;
        if(!saved.group.empty()||!saved.completed.empty()){for(const auto& child:saved.group)if(!verify_profile_undo(child))return false;for(const auto& child:saved.completed)if(!verify_profile_undo(child))return false;return true;}
        if(saved.catalog_i2c){if(!i2c_session_)return false;const auto checked=i2c_session_->verify_i2c_profile(*saved.catalog_i2c,true);last_.i2c=i2c_session_->data();return checked.ok;}
        if(saved.catalog_icx){if(!i2c_session_)return false;const auto checked=i2c_session_->verify_icx_profile(*saved.catalog_icx,true);last_.i2c=i2c_session_->data();return checked.ok;}
        if(saved.catalog_power_saving){if(!power_saving_)return false;const auto checked=power_saving_->verify(*saved.catalog_power_saving,true);last_.power_saving=std::make_shared<PowerSavingData>(power_saving_->state());return checked.ok;}
        if(saved.catalog_clock_gating){if(!clock_gating_)return false;const auto checked=clock_gating_->verify(*saved.catalog_clock_gating,true);last_.clock_gating=std::make_shared<ClockGatingData>(clock_gating_->state());return checked.ok;}
        if(saved.catalog_voltage_tables){if(!voltage_tables_)return false;const auto checked=voltage_tables_->verify(*saved.catalog_voltage_tables,true);last_.voltage_tables=std::make_shared<VoltageTablesData>(voltage_tables_->state());return checked.ok;}
        if(saved.catalog_voltage_limits){if(!voltage_limits_)return false;const auto checked=voltage_limits_->verify(*saved.catalog_voltage_limits,true);last_.voltage_limits=std::make_shared<VoltageLimitsData>(voltage_limits_->state());return checked.ok;}
        if(saved.catalog_integral){if(!power_integral_)return false;const auto checked=power_integral_->verify(*saved.catalog_integral,true);last_.power_integral=std::make_shared<PowerIntegralData>(power_integral_->data());return checked.ok;}
        if(saved.catalog_voltage_policy){if(!voltage_policy_)return false;const auto checked=voltage_policy_->verify(*saved.catalog_voltage_policy,true);last_.voltage_policies=std::make_shared<VoltagePolicyData>(voltage_policy_->state());return checked.ok;}
        if(saved.catalog_timing){if(!timings_)return false;std::vector<TimingRequest> requests;for(const auto& f:saved.catalog_timing->fields)requests.push_back({f.field,f.prior});
            const auto now=timings_->preview(requests);if(!now.ok||!now.no_change||now.helper_token!=saved.catalog_timing->helper_token||now.slot!=saved.catalog_timing->slot||now.codename!=saved.catalog_timing->codename)return false;
            for(const auto& f:saved.catalog_timing->fields){const auto n=std::find_if(now.fields.begin(),now.fields.end(),[&](const auto& x){return x.field==f.field;});if(n==now.fields.end()||n->mask!=f.mask||n->offset!=f.offset||n->reg!=f.reg)return false;}return true;
        }
        if(saved.rail_entry){if(!rail_service_)return false;return rail_undo_current(saved.rail,rail_service_->read());}
        if(saved.advanced_entry){auto current=std::make_unique<Undo>();std::string why;return advanced_capture(saved.advanced,*current,why)&&current->value==saved.value&&layout_equal(current->advanced_layout,saved.advanced_layout);}
        if(saved.curve_entry||(saved.control==ControlId::core&&saved.core_curve_captured)){dc_vf_delta_snapshot curve{};dc_vf_layout layout{};std::vector<dc_vf_point> points;std::string why;
            if(!curve_table(curve,points,why,&layout)||!same_curve(curve,saved.curve)||!same_curve_layout(layout,saved.curve_layout)||!same_curve_mapping(saved.curve_points,points,curve.freq_div))return false;
            if(saved.control==ControlId::core){dc_offset_range range{};if(retry(api_.range,gpu_,0u,&range)!=DC_OK||!range.present||!core_restored(saved.value,range))return false;}return true;
        }
        if(saved.control==ControlId::core){dc_offset_range range{};return retry(api_.range,gpu_,0u,&range)==DC_OK&&range.present&&core_restored(saved.value,range);}
        if(saved.control==ControlId::memory){dc_offset_range range{};dc_mem_offset_scale scale{};const auto step=api_.step?static_cast<int32_t>(api_.step(gpu_)):0;return retry(api_.range,gpu_,2u,&range)==DC_OK&&range.present&&(range.current==saved.value||(step&&range.current==saved.value/step*step))&&retry(api_.scale,gpu_,&scale)==DC_OK&&scale.scale==saved.scale;}
        if(saved.control==ControlId::boost){int32_t current=0;return retry(api_.boost,gpu_,&current)==DC_OK&&current==saved.value;}
        if(saved.control==ControlId::fan){
            dc_gpu_identity fan_id{};dc_fan_state live{};live.size=sizeof(live);
            if(!identity(fan_id)||retry(api_.fan_state,gpu_,&live)!=DC_OK||!identity(fan_id))return false;
            try{FanProfile original;original.slot=fan_id.slot;original.uuid=fan_id.uuid;original.requests=saved.fan;
                // Another interface may answer now; the saved requests are staged for it.
                if(!std::memchr(live.source,0,sizeof(live.source)))return false;
                return fan_profile_matches(stage_fan_profile(original,fan_id,live),live);
            }catch(...){return false;}
        }
        if(saved.control==ControlId::power){PowerSnapshot current;std::string why;if(!power_capture(current,why,saved.power.nominal_only.has_value())||!power_geometry(saved.power,current)||current.board!=saved.power.board)return false;
            for(const auto& row:saved.power.rows){const bool selected=(saved.power.selected_policy&&*saved.power.selected_policy==row.policy)||std::find(saved.power.selected_policies.begin(),saved.power.selected_policies.end(),row.policy)!=saved.power.selected_policies.end()||std::find(saved.power.pin_ids.begin(),saved.power.pin_ids.end(),row.policy)!=saved.power.pin_ids.end();
                if(selected&&!row.board){const auto now=std::find_if(current.rows.begin(),current.rows.end(),[&](const auto& r){return r.policy==row.policy;});if(now==current.rows.end()||now->requested!=row.requested)return false;}}
            std::map<uint32_t,int64_t> expected,actual;for(size_t i=0;i<saved.power.pin_ids.size();++i)expected.emplace(saved.power.pin_ids[i],saved.power.pin_values[i]);for(size_t i=0;i<current.pin_ids.size();++i)actual.emplace(current.pin_ids[i],current.pin_values[i]);return expected==actual;
        }return false;
    }

    bool hold_owned() const { return tuning_ && tuning_->state().maintenance_needed(); }
    // Board power, policies, fan and memory offset leave the held point and its headroom alone.
    static bool hold_compatible_undo(const Undo& u) {
        if (u.curve_entry || u.core_curve_captured || u.advanced_entry || u.rail_entry || u.catalog_timing || u.catalog_icx ||
            u.catalog_i2c || u.catalog_integral || u.catalog_voltage_policy || u.catalog_voltage_tables || u.catalog_voltage_limits ||
            u.catalog_power_saving || u.catalog_clock_gating || u.max_hold_only || u.takes_hold) return false;
        if (u.control==ControlId::power || u.control==ControlId::fan || u.control==ControlId::memory) return true;
        if (u.control!=ControlId::count || (u.group.empty() && u.completed.empty())) return false;
        const auto all=[](const std::vector<Undo>& v){ return std::all_of(v.begin(),v.end(),[](const Undo& c){ return hold_compatible_undo(c); }); };
        return all(u.group) && all(u.completed);
    }
    // Load, scoped and catalog applies classify their own items before any write.
    bool hold_compatible(const Command& cmd) const {
        using Op=Command::Operation;
        if (cmd.operation==Op::apply || cmd.operation==Op::stock)
            return !cmd.rail && !cmd.advanced && (cmd.power_policy || cmd.control==ControlId::power || cmd.control==ControlId::fan || cmd.control==ControlId::memory);
        if (cmd.operation==Op::undo) return !undo_.empty() && hold_compatible_undo(undo_.back());
        return cmd.operation==Op::load_profile || cmd.operation==Op::apply_scoped_profile || cmd.operation==Op::apply_catalog_profile;
    }
    // Limits raised by another window's hold or left by a crashed one are nobody's choice:
    // profiles take the values from before.
    std::optional<HeadroomRaise> outside_raise() {
        if (!tuning_) return {};
        tuning_->check_marker();
        const auto state=tuning_->state();
        const auto* raise=state.marker.outside();
        return raise ? std::optional<HeadroomRaise>(*raise) : std::nullopt;
    }
    ActionResult release_hold() {
        ActionResult out; out.ok=true;
        if (!tuning_ || !maintenance_needed()) { out.message="No owned V/F hold"; return out; }
        const auto r=tuning_->release(); last_.tuning=tuning_->state();
        out.ok=r.ok; out.may_have_changed=r.may_have_changed; out.message=r.message; return out;
    }
    // Python restore_raised_limits_now (the button) and _sync_hold_headroom (the
    // setting turned off): only on the user's click or untick, never on its own.
    // Nothing raised by this session issues nothing; the hold stays. The result
    // is Python's "headroom: <restore message>" line alone; the button's
    // hold-still-in-force note is the Classic log's own untagged line.
    ActionResult restore_raised_limits() {
        ActionResult out;
        if (!tuning_ || !tuning_->state().headroom) { out.ok=true; out.message="headroom: no raised limits to restore"; return out; }
        const auto r=tuning_->restore_raised(); last_.tuning=tuning_->state();
        out.ok=r.ok; out.may_have_changed=r.may_have_changed; out.message="headroom: "+r.message;
        return out;
    }
    ActionResult release_frequency(bool any=false) {
        ActionResult out; out.ok=true;
        if (!frequency_) return out;
        const auto r=frequency_->release(any); last_.frequency=frequency_->data();
        out.ok=r.ok; out.may_have_changed=r.may_have_changed; out.message=r.message; return out;
    }
    ActionResult frequency_action(const Command& cmd) {
        ActionResult out;
        if (!frequency_) { out.message="Frequency lock service unavailable"; return out; }
        if (cmd.operation==Command::Operation::frequency_lock_release) return release_frequency(true);
        last_.frequency=frequency_->read();
        if (cmd.operation==Command::Operation::frequency_lock_refresh) {
            out.ok=last_.frequency.tables_current || last_.frequency.legacy_known;
            out.message=last_.frequency.message; return out;
        }
        const bool legacy=cmd.operation==Command::Operation::frequency_legacy_p0_max_fan;
        if (legacy ? (!last_.frequency.legacy_known || !last_.frequency.legacy_available) : !last_.frequency.nvml_capable) {
            out.message=last_.frequency.message; return out;
        }
        // Validate the intended acquisition before releasing a working owner.
        // The service repeats these checks after handover, under its GPU lock.
        if (!legacy) {
            const auto& f=last_.frequency;
            const auto low=cmd.operation==Command::Operation::frequency_lock_max ? f.maximum_mhz.value_or(0) : cmd.frequency_min_mhz;
            const auto high=cmd.operation==Command::Operation::frequency_lock_max ? f.maximum_mhz.value_or(0) : cmd.frequency_max_mhz;
            if (!f.tables_current || !f.minimum_mhz || !f.maximum_mhz || low<*f.minimum_mhz || low>high || high>*f.maximum_mhz) {
                out.message="Frequency range is outside current lockable bounds; existing owners retained"; return out;
            }
            bool i2c_clock=false;
            if (i2c_session_) { const auto& i=i2c_session_->data();
                i2c_clock=i.clock_owned && f.current && f.current->minimum==i.clock_mhz && f.current->maximum==i.clock_mhz;
            }
            if (!f.current_known || (f.current && !i2c_clock && f.ownership.mode!=FrequencyLockMode::nvml)) {
                out.message="Competing frequency state is unreadable or foreign; existing owners retained"; return out;
            }
            dc_vf_lock_status vf{};
            // NVML range locking has an independent request channel. Missing
            // V/F capability must not remove a qualified frequency control.
            if (api_.tuning.vf_status && retry(api_.tuning.vf_status,gpu_,0,0u,&vf)==DC_OK && !vf.error[0] &&
                vf.locked && (!tuning_ || !tuning_->state().owned)) {
                out.message="A foreign V/F hold is active; existing owners retained"; return out;
            }
        }
        // Capture the fan Undo before changing either half of this combined action.
        dc_fan_snapshot fan_before{};
        if (legacy) {
            dc_fan_capabilities caps{}; caps.size=sizeof(caps);
            if (!api_.fan_set || !api_.fan_restore || retry(api_.fan_caps,gpu_,&caps)!=DC_OK || !caps.manual ||
                caps.min>100 || caps.max!=100 || !capture_fan(fan_before)) {
                out.message="Fresh manual fan capability and captured requests are required for P0 + maximum fan"; return out;
            }
        }
        if(legacy)before_history("p0-max-fan",[this]{return history_fan();});
        std::string i2c_released;
        if (i2c_session_ && i2c_session_->holds_clock()) {
            out=i2c_session_->release(); last_.i2c=i2c_session_->data(); if (!out.ok) return out;
            i2c_released="I2C: "+out.message+"; ";
        }
        if (tuning_ && tuning_->state().maintenance_needed()) { out=release_hold(); if (!out.ok) { out.message=i2c_released+out.message; return out; } drop_released_hold_entries(); }
        const bool retained_legacy=frequency_->data().ownership.mode==FrequencyLockMode::legacy_p0 &&
            frequency_->data().ownership.confirmed && !frequency_->data().ownership.recovery;
        const auto r=legacy ? frequency_->hold_legacy_p0() :
            cmd.operation==Command::Operation::frequency_lock_max ? frequency_->lock_max() :
            frequency_->apply(cmd.frequency_min_mhz,cmd.frequency_max_mhz);
        last_.frequency=frequency_->data(); out.ok=r.ok; out.may_have_changed|=r.may_have_changed; out.message=i2c_released+r.message;
        if (legacy && out.ok) {
            // The established fan path independently captures and verifies its
            // request immediately before writing, retaining its typed Undo.
            Command fan; fan.operation=Command::Operation::apply; fan.control=ControlId::fan; fan.value=100;
            const auto applied=execute(fan);
            out.ok=applied.ok; out.may_have_changed|=applied.may_have_changed; out.message+="; "+applied.message;
            if (!applied.ok && !retained_legacy) {
                const auto released=release_frequency(); out.may_have_changed|=released.may_have_changed;
                out.message+="; "+released.message;
            }
        }
        return out;
    }
    // own_frequency: this window's confirmed NVML lock, which Max it releases first, does not count.
    // unread: no lock was seen, but a status could not be read.
    bool locks_clear(std::string& why, bool own_frequency, bool& unread) {
        dc_vf_lock_status vf{}; dc_clk_lock_status clock{}; unread=false; why.clear();
        const auto unavailable=[&](const char* text, const char* error) {
            unread=true; if (why.empty()) why=std::string(text)+(error[0] ? ": "+std::string(error) : "");
        };
        if (!api_.tuning.vf_status || !api_.tuning.clock_status) unavailable("Clock/V/F hold status interfaces unavailable","");
        if (api_.tuning.vf_status && (retry(api_.tuning.vf_status,gpu_,0,0u,&vf)!=DC_OK || vf.error[0])) {
            unavailable("V/F hold status unavailable",vf.error); vf.locked=0;
        }
        if (api_.tuning.clock_status && (retry(api_.tuning.clock_status,gpu_,&clock)!=DC_OK || clock.error[0])) {
            unavailable("Frequency-lock status unavailable",clock.error); clock.locked=0;
        }
        const auto owned_clock=[&]{ if (!own_frequency || !frequency_) return false; const auto& o=frequency_->data().ownership;
            return o.mode==FrequencyLockMode::nvml && o.confirmed && !o.recovery && o.range && *o.range==FrequencyRange{clock.min_mhz,clock.max_mhz}; };
        if (vf.locked || (clock.locked && !owned_clock())) { why="A clock or V/F hold is already active; release its owner first"; unread=false; return false; }
        return !unread;
    }
    // False when another lock, a recovery or a raise is in force: Max it then
    // writes nothing. A state that cannot be read only takes the hold away.
    bool max_hold_ready(std::string& why, std::string& hold_unavailable, bool own_frequency=false) {
        bool unread=false;
        if (!locks_clear(why, own_frequency, unread)) {
            if (!unread) return false;
            hold_unavailable=std::move(why); why.clear();
        }
        if (api_.tuning.recovery_pending && api_.tuning.recovery_pending(gpu_)) {
            why = "Resolve the pending V/F recovery before Max it.";
            return false;
        }
        if (api_.tuning.headroom_record) {
            dc_rails_hold_record record{}; record.size = sizeof(record);
            if (retry(api_.tuning.headroom_record, gpu_, &record) != DC_OK) {
                if (hold_unavailable.empty()) hold_unavailable = "The existing voltage headroom record cannot be read.";
            } else if (record.present) {
                why = "The existing voltage headroom record must be clear before Max it.";
                return false;
            }
        }
        return true;
    }
    static void drop_max_hold(MaxItPlan& plan, const std::string& why) {
        if (!plan.hold || why.empty()) return;
        plan.hold=false; plan.unavailable.push_back({"V/F point hold",why});
    }
    ActionResult hold_action(const Command& cmd, bool allow_skipped_headroom=false) {
        ActionResult out; dc_gpu_identity id{}; dc_vf_delta_snapshot snap{}; std::vector<dc_vf_point> points; std::string why;
        if (!tuning_ || !identity(id) || !curve_table(snap,points,why)) { out.message="Fresh curve or GPU identity unavailable: "+why; return out; }
        if (!same_curve_mapping(cmd.expected_curve,points,snap.freq_div) || cmd.expected_curve_freq_div!=snap.freq_div) { out.message="Curve geometry changed; refresh before holding a point"; return out; }
        for (const auto& p:points) { auto old=std::find_if(cmd.expected_curve.begin(),cmd.expected_curve.end(),[&](const auto& q){return q.idx==p.idx;});
            if (old==cmd.expected_curve.end() || old->delta_khz!=p.delta_khz) { out.message="Curve request changed; refresh before holding a point"; return out; } }
        const auto point=std::find_if(points.begin(),points.end(),[&](const auto& p){return p.idx==cmd.hold_point_index;});
        if (point==points.end() || !std::isfinite(point->volt_mv) || point->volt_mv<=0 || point->volt_mv*1000>UINT32_MAX) { out.message="Selected curve voltage unavailable"; return out; }
        bool xoc=false; if (!effective_xoc(xoc)) { out.message="XOC state unreadable"; return out; }
        if (maintenance_needed()) { out=release_hold(); if (!out.ok) return out; }
        ++hold_request_serial_;
        const auto r=tuning_->hold(6,static_cast<uint32_t>(std::llround(point->volt_mv*1000)),cmd.hold_headroom,cmd.headroom_margin_mv,xoc,allow_skipped_headroom);
        last_.tuning=tuning_->state(); out.ok=r.ok; out.may_have_changed|=r.may_have_changed; out.message=r.message; return out;
    }
    std::optional<double> max_hold_ceiling_mv() {
        if (!api_.rails.limits || !api_.hold_ceiling) return std::nullopt;
        for (int attempt=0; attempt<2; ++attempt) {
            dc_rails_limit_set limits{}; limits.size=sizeof(limits);
            if (api_.rails.limits(gpu_, &limits)!=DC_OK || !(limits.present & 1u)) continue;
            const auto& rail=limits.rails[0];
            if (rail.absolute_ok!=1) continue;
            // Feed the fresh NVVDD fields to the same ceiling calculation as
            // Rails::apply_hold, including reliability boost and effective cap.
            const auto number=[](double value) { return dc_rl_value{DC_RL_FLOAT,0,0,0,value}; };
            dc_rl_row row{}; row.size=sizeof(row); row.bases_kind=DC_RL_BASES_MAPPING;
            for (size_t field=0; field<DC_RL_FIELDS; ++field) {
                row.limit[field]=number(rail.fields[field]);
                if (rail.has_base==1) row.base[field]=number(rail.base[field]);
            }
            row.boost_mv=number(rail.boost_mv);
            if (rail.has_effective==1) row.effective_mv=number(rail.effective_mv);
            dc_rl_value ceiling{};
            if (api_.hold_ceiling(&row,&ceiling)==DC_OK && ceiling.kind==DC_RL_FLOAT &&
                std::isfinite(ceiling.f) && ceiling.f>0) return ceiling.f;
        }
        return std::nullopt;
    }
    ActionResult max_action(const Command& cmd) {
        ActionResult result; dc_gpu_identity id{}; std::string why;
        if (!tuning_ || !api_.lock || !api_.unlock || api_.lock(gpu_)!=DC_OK) { result.message="Max it interfaces unavailable"; return result; }
        struct Unlock { CoreApi& a; dc_gpu* g; ~Unlock(){a.unlock(g);} } lock{api_,gpu_};
        if (!identity(id)) { result.message="GPU identity changed"; return result; }
        const auto fresh=read(true);
        if (!fresh.max_it.ready()) { result.message="Max it preflight: "+fresh.max_it.reason; return result; }
        auto targets=fresh.max_it;
        // A step that became unavailable is skipped and reported; a different target needs a new look.
        if (const auto& shown=cmd.expected_max_it; shown && ((targets.fan_percent && targets.fan_percent!=shown->fan_percent) ||
                                                             (targets.board_mw && targets.board_mw!=shown->board_mw))) {
            result.message = "The fan or board power target changed. Review the updated Max it targets.";
            return result;
        }
        if (cmd.expected_curve_freq_div!=fresh.curve_freq_div ||
            !same_curve_mapping(cmd.expected_curve,fresh.curve,fresh.curve_freq_div)) { result.message="Max it needs the current complete curve"; return result; }
        for (const auto& p:fresh.curve) { auto previous=std::find_if(cmd.expected_curve.begin(),cmd.expected_curve.end(),[&](const auto& q){return p.idx==q.idx;});
            if (previous==cmd.expected_curve.end() || previous->delta_khz!=p.delta_khz) { result.message="Curve changed since Max it was requested"; return result; } }
        CurvePlanRequest request; request.kind=CurvePlanKind::ramp; request.points=fresh.curve; request.freq_div=fresh.curve_freq_div;
        request.step_khz=fresh.curve_step_khz; request.max_abs_delta_khz=fresh.curve_max_abs_delta_khz;
        request.max_rise_khz=fresh.curve_model_max_rise_khz; request.cap_mv=cmd.curve_cap_mv; request.floor_mv=cmd.curve_floor_mv;
        auto plan=tuning_->prepare_max(api_.planner,request,clock_step_measured_);
        if (!plan.ok) { result.message="Max it plan refused before writes: "+plan.message; return result; }
        const auto highest_point=[&](double cap_mv) {
            const dc_vf_point* point=nullptr;
            for (const auto& p:fresh.curve)
                if (p.volt_mv<=cap_mv && (!point || p.volt_mv>point->volt_mv)) point=&p;
            return point;
        };
        const dc_vf_point* selected=highest_point(cmd.curve_cap_mv);
        if (!selected) { result.message="No curve point at or below the cap; no writes issued"; return result; }
        std::vector<ProfileItem> items;
        const auto capture=[&](bool offered,const char* name,ControlId control,const ProfileJson& target) {
            if (!offered) return;
            ProfileItem item; why.clear();
            if (profile_item(control,&target,item,why)) items.push_back(std::move(item));
            else targets.unavailable.push_back({name,"The starting request could not be captured: "+why});
        };
        capture(targets.fan_percent!=0,"Fan",ControlId::fan,{{"mode","manual"},{"value",targets.fan_percent},{"unit","%"}});
        capture(targets.board_mw!=0,"Board power",ControlId::power,{{"value",targets.board_mw},{"unit","mW"}});
        capture(targets.boost,"Voltage boost",ControlId::boost,{{"value",100},{"unit","%"}});
        Undo curve_before{}; curve_before.control=ControlId::count; curve_before.curve_entry=true;
        if (!curve_table(curve_before.curve,curve_before.curve_points,why,&curve_before.curve_layout)) { result.message="Max it curve capture failed: "+why; return result; }
        if (curve_before.curve.freq_div!=fresh.curve_freq_div ||
            !same_curve_mapping(fresh.curve,curve_before.curve_points,curve_before.curve.freq_div)) {
            result.message="V/F curve changed during Max it capture"; return result;
        }
        for (const auto& p:curve_before.curve_points) {
            const auto old=std::find_if(fresh.curve.begin(),fresh.curve.end(),[&](const auto& q){return q.idx==p.idx;});
            if (old==fresh.curve.end() || old->delta_khz!=p.delta_khz) { result.message="Curve changed since Max it was requested"; return result; }
        }
        // This window's frequency lock and V/F hold go only after the checks above, which write nothing.
        std::string released;
        if (frequency_ && frequency_->needs_cleanup()) {
            const auto r=release_frequency(); result.may_have_changed|=r.may_have_changed; released=r.message;
            if (!r.ok) { result.message=released; return result; }
        }
        if (maintenance_needed()) {
            const auto r=release_hold(); result.may_have_changed|=r.may_have_changed;
            released+=(released.empty() || r.message.empty() ? "" : "; ")+r.message;
            if (!r.ok) { result.message=released; return result; }
        }
        result.message=released;
        why.clear(); std::string hold_unavailable;
        if (!max_hold_ready(why,hold_unavailable)) { result.message=released.empty() ? why : released+"; Max it stopped before other writes: "+why; return result; }
        HistoryScope history(*this,"max-it",[this]{Command request;request.annotation_snapshot=history_annotations_;return capture_full_document(request);},false);
        Undo group{}; group.control=ControlId::count; remember(group,false); suppress_undo_=true;
        struct Unsuppress { bool& flag; ~Unsuppress(){flag=false;} } unsuppress{suppress_undo_};
        auto step=[&](const char* name,const Command& action,const Undo& before) {
            undo_.back().group.push_back(before); const auto r=execute(action);
            if (!r.may_have_changed) undo_.back().group.pop_back(); result.may_have_changed|=r.may_have_changed;
            if (!result.message.empty()) result.message+="\n"; result.message+=r.message; result.steps.push_back({name,r.ok,r.message}); return r.ok;
        };
        const auto report=[&](const char* name,bool done,const std::string& message) {
            if (!result.message.empty()) result.message+="\n";
            result.message+=message; result.steps.push_back({name,done,message});
        };
        // As released: the order keeps headroom ahead of clocks, and a card that
        // refuses one of these steps still gets the rest. Only the curve decides
        // whether the hold follows.
        drop_max_hold(targets,hold_unavailable);
        const auto skip=[&](const char* name) {
            for (const auto& row:targets.unavailable) if (row.step==name) report(name,false,row.step+" skipped. "+row.why);
        };
        bool okay=true;
        const std::pair<ControlId,const char*> knobs[]={{ControlId::fan,"Fan"},{ControlId::power,"Board power"},{ControlId::boost,"Voltage boost"}};
        for (const auto& [control,name]:knobs) {
            skip(name);
            for (const auto& item:items) if (item.undo.control==control && item.changed && !step(label(control),item.command,item.undo)) okay=false;
        }
        bool curve_ok=true;
        // Power and boost can change evaluated frequencies without changing the
        // signed V/F requests. Replan from that new evaluation, but never adopt
        // a different curve or a request changed by another actor.
        std::vector<dc_vf_point> post_points;
        dc_vf_delta_snapshot post_curve{}; dc_vf_layout post_layout{};
        {
            dc_gpu_identity current_id{}; std::string capture_error;
            bool valid=identity(current_id) && curve_table(post_curve,post_points,capture_error,&post_layout) &&
                same_curve(curve_before.curve,post_curve) && same_curve_layout(curve_before.curve_layout,post_layout) &&
                same_curve_mapping(curve_before.curve_points,post_points,post_curve.freq_div);
            if (!valid) {
                curve_ok=false;
                report("V/F curve",false,"V/F curve or signed requests changed after Max it controls; refresh the curve");
            } else {
                bool evaluation_changed=false;
                for (const auto& p:post_points) {
                    const auto old=std::find_if(request.points.begin(),request.points.end(),[&](const auto& q){return q.idx==p.idx;});
                    if (old==request.points.end() || old->freq_mhz!=p.freq_mhz) evaluation_changed=true;
                }
                request.points=post_points;
                if (evaluation_changed) {
                    plan=tuning_->prepare_max(api_.planner,request,clock_step_measured_);
                    if (!plan.ok) { curve_ok=false; report("V/F curve",false,"V/F replan refused: "+plan.message); }
                }
            }
        }
        std::string target_note;
        if (curve_ok && cmd.hold_headroom) {
            // Boost can move the rail ceiling. Use its post-boost value for both
            // the ramp and the hold; explicit manual holds retain their own checks.
            const auto ceiling=max_hold_ceiling_mv();
            if (ceiling && selected->volt_mv>*ceiling+0.001) {
                selected=highest_point(*ceiling);
                std::ostringstream text;
                text.imbue(std::locale::classic()); text.precision(10);
                text<<"Requested cap "<<cmd.curve_cap_mv<<" mV, NVVDD ceiling "<<*ceiling<<" mV";
                if (selected) {
                    request.cap_mv=selected->volt_mv;
                    plan=tuning_->prepare_max(api_.planner,request,clock_step_measured_);
                    text<<", curve and hold target "<<selected->volt_mv<<" mV";
                    if (!plan.ok) text<<". Ramp refused: "<<plan.message;
                } else text<<". No V/F point is at or below the ceiling.";
                target_note=text.str();
                curve_ok=selected && plan.ok;
                if (!curve_ok) report("V/F curve",false,target_note);
            }
        }
        if (curve_ok && !plan.changes.empty()) { Command curve=cmd; curve.operation=Command::Operation::apply_curve; curve.expected_curve=post_points; curve.expected_curve_freq_div=post_curve.freq_div; curve.expected_curve_layout=std::make_shared<const dc_vf_layout>(post_layout); curve.curve_deltas=plan.changes; curve_ok=step("V/F curve",curve,curve_before); }
        okay=okay && curve_ok;
        if (!curve_ok) report("V/F point hold",false,"V/F point hold skipped. The V/F curve step did not complete.");
        else if (!targets.hold) skip("V/F point hold");
        else {
            Command hold=cmd; hold.operation=Command::Operation::hold_curve_point; hold.hold_point_index=selected->idx;
            dc_vf_delta_snapshot updated{}; std::string capture_error;
            if (!curve_table(updated,hold.expected_curve,capture_error) || updated.freq_div!=fresh.curve_freq_div ||
                !same_curve_mapping(fresh.curve,hold.expected_curve,updated.freq_div)) {
                if (capture_error.empty()) capture_error="V/F point mapping changed";
                okay=false; report("V/F point hold",false,"Hold skipped: "+capture_error);
            } else {
                hold.expected_curve_freq_div=updated.freq_div;
                const auto r=hold_action(hold,true);
                okay=okay && r.ok; result.may_have_changed|=r.may_have_changed;
                // A group that took the hold is not hold-compatible, so its Undo releases the hold first.
                if (r.may_have_changed && tuning_->state().maintenance_needed()) {
                    if (undo_.back().group.empty()) undo_.back().max_hold_only=hold_request_serial_;
                    else undo_.back().takes_hold=true;
                }
                report("V/F point hold",r.ok,target_note.empty() ? r.message : target_note+". "+r.message);
            }
        }
        if (undo_.back().group.empty() && !undo_.back().max_hold_only) undo_.pop_back();
        // Trimmed only now, so a group that only holds never displaces a restorable entry.
        else if (!catalog_grouping_ && !hold_only_entry(undo_.back())) while (undo_.size() > 32) undo_.erase(undo_.begin());
        result.ok=okay; result.message=(okay?"Max it applied: ":"Max it incomplete; captured Undo retained: ")+result.message; return result;
    }
    static int32_t DC_CALL reset_statics(void* context,const dc_cl_statics*,dc_cl_statics* out) {
        *out=static_cast<Client*>(context)->power_statics(); return 0;
    }
    ActionResult reset_action() {
        ActionResult out; std::string why;
        if (!api_.reset_all || !api_.lock || !api_.unlock || api_.lock(gpu_)!=DC_OK) { out.message="Reset interfaces unavailable"; return out; }
        struct Unlock { CoreApi& a; dc_gpu* g; ~Unlock(){a.unlock(g);} } lock{api_,gpu_};
        dc_gpu_identity id{}; if (!identity(id)) { out.message="GPU identity unavailable"; return out; }
        std::string i2c_failure; // An unreachable controller keeps its own request. Only a held clock stands in the way of the rest.
        if (i2c_session_ && i2c_session_->owned()) {
            out=i2c_session_->release(); last_.i2c=i2c_session_->data();
            if (!out.ok && i2c_session_->holds_clock()) return out;
            if (!out.ok) i2c_failure=out.message;
        }
        if (maintenance_needed()) { out=release_hold(); if (!out.ok) return out; }
        bool xoc=false; if (!effective_xoc(xoc)) { out.ok=false; out.message="XOC state unavailable"; return out; }
        const auto fresh=read(true); Undo saved{}; saved.control=ControlId::count; std::string omitted;
        bool core_captured=false;
        // What is not captured here cannot be undone, so one failed read must not decide it.
        const auto captured=[](const auto& read) { for (int i=0;i<3;++i) if (read()) return true; return false; };
        for (auto c:{ControlId::core,ControlId::memory,ControlId::power,ControlId::fan,ControlId::boost}) {
            // Fans are kept row by row: a profile item cannot describe requests that differ between fans.
            Undo fan{}; fan.control=c; ProfileItem item;
            if (c==ControlId::fan ? api_.fan_restore && captured([&]{ return capture_fan(fan.fan); }) : captured([&]{ return profile_item(c,nullptr,item,why); }))
                saved.group.push_back(c==ControlId::fan ? fan : item.undo);
            else { if (!omitted.empty()) omitted+=", "; omitted+=label(c); }
            if (c==ControlId::core) core_captured=!saved.group.empty();
        }
        Undo curve{}; curve.control=ControlId::count; curve.curve_entry=true;
        if (!core_captured) { if (captured([&]{ return curve_table(curve.curve,curve.curve_points,why,&curve.curve_layout); })) saved.group.push_back(curve); else omitted+=", V/F curve"; }
        for (const auto& a:fresh.advanced_controls) { Undo u{}; if (captured([&]{ return advanced_capture(a.id,u,why) && advanced_preflight(a.id,u.value,u,why); })) saved.group.push_back(u); else omitted+=", "+a.label; }
        if (rail_service_) { const auto rows=rail_service_->read();
            for (uint32_t rail=0;rail<DC_RAILS_COUNT;++rail) for (uint32_t field=0;field<DC_RAILS_LIMIT_FIELDS;++field) {
                const auto& r=rows[rail]; if (!r.type || !r.fields[field].requested_uv || r.fields[field].stale) continue;
                Undo u{}; u.control=ControlId::count; u.rail_entry=true; u.rail={static_cast<int>(rail),field,*r.type,*r.fields[field].requested_uv}; saved.group.push_back(u);
            }
        }
        if (!saved.group.empty()) remember(saved);
        std::vector<dc_reset_step> steps(DC_RESET_STEPS_MAX); for (auto& s:steps) s.size=sizeof(s);
        uint32_t count=0; dc_rails_setter_writes writes{}; writes.size=sizeof(writes); dc_error error{}; error.size=sizeof(error);
        PolicyInputs inputs{this,power_statics()}; out.may_have_changed=true;
        dc_status status=DC_E_FAILED;
        before_full_history("reset-all");
        try { status=api_.reset_all(gpu_,confirm_clamp,this,policy_inputs,&inputs,reset_statics,this,xoc?1:0,steps.data(),static_cast<uint32_t>(steps.size()),&count,&writes,&error); }
        catch (...) { count=0; }
        out.ok=status==DC_OK && count<=steps.size() && i2c_failure.empty(); out.message.clear();
        if (!i2c_failure.empty()) { out.message="\nI2C controller: "+i2c_failure; out.steps.push_back({"I2C controller",false,i2c_failure}); }
        if (count<=steps.size()) for (uint32_t i=0;i<count;++i) { out.ok=out.ok && steps[i].ok!=0; out.message+="\n"+std::string(steps[i].name)+": "+steps[i].message;
            out.steps.push_back({steps[i].name,steps[i].ok!=0,steps[i].message}); }
        // Keep only changed or unreadable requests. An untouched field does not
        // become ours to replay merely because Reset inspected it.
        if (!saved.group.empty() && !undo_.empty()) {
            const auto rail_now=rail_service_ ? rail_service_->read() : std::array<RailRow,DC_RAILS_COUNT>{};
            auto unchanged=[&](const Undo& before) {
                if (before.rail_entry) return rail_undo_current(before.rail,rail_now);
                if (before.advanced_entry) { Undo after{}; return advanced_capture(before.advanced,after,why) && layout_equal(before.advanced_layout,after.advanced_layout) && before.value==after.value; }
                if (before.curve_entry) { dc_vf_delta_snapshot after{}; std::vector<dc_vf_point> points;
                    dc_vf_layout layout{}; return curve_table(after,points,why,&layout) && same_curve(before.curve,after) && same_curve_layout(before.curve_layout,layout) && same_curve_mapping(before.curve_points,points,after.freq_div); }
                if (before.control==ControlId::fan) { dc_fan_snapshot after{}; return capture_fan(after) && std::memcmp(&before.fan,&after,sizeof(after))==0; }
                ProfileItem after; if (!profile_item(before.control,nullptr,after,why)) return false;
                if (before.control==ControlId::power) return before.power.board==after.undo.power.board && before.power.pin_ids==after.undo.power.pin_ids && before.power.pin_values==after.undo.power.pin_values && power_geometry(before.power,after.undo.power) &&
                    std::equal(before.power.rows.begin(),before.power.rows.end(),after.undo.power.rows.begin(),[](const auto& a,const auto& b){ return a.board || a.requested==b.requested; });
                if (before.control==ControlId::core) return before.value==after.undo.value && before.core_curve_captured==after.undo.core_curve_captured && (!before.core_curve_captured || (same_curve(before.curve,after.undo.curve) && same_curve_mapping(before.curve_points,after.undo.curve_points,after.undo.curve.freq_div)));
                return before.value==after.undo.value && before.scale==after.undo.scale;
            };
            auto& group=undo_.back().group;
            group.erase(std::remove_if(group.begin(),group.end(),unchanged),group.end());
            // Reset also returned policies nobody had pinned in this session. Undo sends those that can be sent back.
            for (auto& item:group) if (item.control==ControlId::power)
                for (const auto& row:item.power.rows)
                    if (!row.board && !derived_named(row) && (row.writable || row.named_current) && row.consistent && row.requested>=row.minimum && row.requested<=row.maximum)
                        item.power.selected_policies.push_back(row.policy);
            if (group.empty()) undo_.pop_back();
        }
        if (!omitted.empty()) out.message+="\nUndo unavailable for uncaptured controls: "+omitted;
        if (error.message[0]) out.message+="\n"+std::string(error.message);
        out.message=(out.ok?"Reset controls completed":"Reset incomplete")+out.message;
        return out;
    }
    // Timing edits are kept in this record and in profile entries. Each has to
    // recognise what the others wrote, or its Undo would take it for foreign.
    static void note_timing_edit(std::vector<Undo>& entries, const TimingBatchPlan& issued) {
        for (auto& item:entries) {
            if (item.catalog_timing) note_timing_writes(*item.catalog_timing,issued);
            note_timing_edit(item.group,issued); note_timing_edit(item.completed,issued);
        }
    }
    void note_timing_edit(const std::optional<TimingBatchPlan>& issued) {
        if (!issued) return;
        if (timing_undo_) note_timing_writes(*timing_undo_,*issued);
        note_timing_edit(undo_,*issued);
    }
    ActionResult timing_action(const Command& cmd) {
        ActionResult out;
        const auto filed_revision=timing_data_.capture_revision;
        auto publish = [&] {
            timing_data_.undo_available = timing_undo_.has_value();
            timing_data_.initial_available = timings_ && timings_->initial_snapshot().has_value();
            timing_data_.identity=opened_;
            if(timing_data_.snapshot.ok && !timing_data_.snapshot.helper_token.empty()) timing_data_.helper_token=timing_data_.snapshot.helper_token;
            last_.timings = std::make_shared<TimingViewData>(timing_data_);
        };
        if (cmd.operation == Command::Operation::timings_select_helper || cmd.operation==Command::Operation::timings_forget_helper) {
            if (timing_undo_) { out.message = "Undo the selected timing edit before changing helpers"; return out; }
            if(timing_owner_!=TimingOwner::none||timing_data_.capture_hold_pending||timing_data_.capture_workload_pending||timing_data_.capture_running||(timing_cuda_&&timing_cuda_->pending())){out.message="Release owned timing capture resources before changing helpers";return out;}
            if(cmd.operation==Command::Operation::timings_forget_helper){timing_backup_token_.clear();timing_backup_path_.clear();timings_.reset();timing_transport_.reset();timing_data_={};out.ok=true;out.message="Timing helper cleared; saved registration may now be forgotten";publish();return out;}
            if (cmd.timing_helper_path.empty()) { out.message = "Select an absolute nvtune helper path"; return out; }
            auto transport = make_timing_transport(cmd.timing_helper_path);
            std::string why;
            if (!transport || !transport->pin(why)) { out.message = why.empty() ? "Helper could not be opened" : why; return out; }
            const auto helper_token=transport->token(); transport->unpin();
            timing_backup_token_.clear();timing_backup_path_.clear();timings_.reset(); timing_transport_ = std::move(transport); timing_data_ = {};
            timing_data_.helper_path = cmd.timing_helper_path;
            timing_data_.helper_token=helper_token;
            TimingsApi a; a.identity=api_.identity; a.telemetry=api_.telemetry; a.capabilities=api_.capabilities; a.lock=api_.lock; a.unlock=api_.unlock;
            timings_ = std::make_unique<TimingsService>(a,gpu_,opened_,*timing_transport_);
            out.ok=true; out.message="Timing helper selected; Read fields captures this adapter";
        } else if (cmd.operation==Command::Operation::timings_release_capture_hold) { out=release_timing_capture_resources();
        } else if (!timings_) { out.message="Choose the nvtune helper first";
        } else if (cmd.operation==Command::Operation::timings_capture_p0) { out=capture_p0(cmd);
        } else if (cmd.operation == Command::Operation::timings_read) {
            timing_data_.preview.reset();
            timing_data_.batch_preview.reset(); ++timing_data_.capture_revision;
            auto fresh=timings_->capture(); out.ok=fresh.ok; out.message=fresh.message;
            if (fresh.ok) timing_data_.snapshot=std::move(fresh);
            else { timing_data_.snapshot.ok=false; timing_data_.snapshot.message=out.message; }
        } else if (cmd.operation == Command::Operation::timings_preview) {
            timing_data_.batch_preview.reset();
            timing_data_.preview=timings_->preview(cmd.timing_field,cmd.timing_value);
            out.ok=timing_data_.preview->ok; out.message=timing_data_.preview->message;
        } else if (cmd.operation == Command::Operation::timings_apply) {
            if (!timing_data_.preview || !timing_data_.preview->ok || timing_data_.preview->field!=cmd.timing_field || timing_data_.preview->value!=cmd.timing_value) {
                out.message="Preview the selected field and value before Apply";
            } else {
                const auto earlier=timing_undo_;
                // Command::enabled carries the "Write despite range warnings" box.
                const auto r=timings_->apply(*timing_data_.preview,[&](const TimingPlan& p) { TimingHistoryScope pinned(*this);ensure_timing_backup(true);before_full_history("timing-write");merge_timing_undo(timing_undo_,timing_undo_record(p)); publish(); },cmd.enabled?TimingRange::user_override:TimingRange::enforce);
                out.ok=r.ok; out.may_have_changed=r.may_have_changed; out.message=r.message;
                if (!r.may_have_changed) timing_undo_=earlier;
                else if (r.undo) note_timing_edit(timing_undo_record(*r.undo));
                timing_data_.preview.reset();
                if (r.may_have_changed) timing_data_.snapshot=timings_->capture();
            }
        } else if (cmd.operation == Command::Operation::timings_undo) {
            if (!timing_undo_) { out.message="No timing edit to undo";
            } else {
                const auto r=timings_->restore(*timing_undo_);
                out.ok=r.ok; out.may_have_changed=r.may_have_changed; out.message=r.message;
                note_timing_edit(r.undo);
                if (r.ok) timing_undo_.reset();
                timing_data_.preview.reset(); timing_data_.batch_preview.reset();
                timing_data_.snapshot=timings_->capture(); ++timing_data_.capture_revision;
            }
        } else if (cmd.operation == Command::Operation::timings_preview_batch) {
            timing_data_.preview.reset();
            if (!cmd.timing_editor) { out.message="No staged timing fields"; }
            else {
                timing_data_.batch_preview=timings_->preview(cmd.timing_editor->fields);
                out.ok=timing_data_.batch_preview->ok; out.message=timing_data_.batch_preview->message;
            }
        } else if (cmd.operation == Command::Operation::timings_apply_batch || cmd.operation == Command::Operation::timings_restore_initial) {
            const bool initial=cmd.operation==Command::Operation::timings_restore_initial;
            bool matched=initial;
            if (!initial && cmd.timing_editor && timing_data_.batch_preview && timing_data_.batch_preview->ok) {
                const auto& plans=timing_data_.batch_preview->fields;
                const auto& requests=cmd.timing_editor->fields;
                matched=plans.size()==requests.size();
                for (const auto& plan:plans) if (matched) {
                    matched=std::count_if(requests.begin(),requests.end(),[&](const auto& request) {
                        return request.field==plan.field && request.value==plan.value;
                    })==1;
                }
            }
            if (!matched) { out.message="Preview every staged timing field before Apply"; }
            else {
                const auto earlier=timing_undo_;
                const auto before=[&](const TimingBatchPlan& saved) { TimingHistoryScope pinned(*this);ensure_timing_backup(true);before_full_history("timing-write");timing_undo_=earlier;merge_timing_undo(timing_undo_,saved); publish(); };
                const auto r=initial ? timings_->restore_initial(before) : timings_->apply(*timing_data_.batch_preview,before,cmd.enabled?TimingRange::user_override:TimingRange::enforce);
                out.ok=r.ok; out.may_have_changed=r.may_have_changed; out.message=r.message;
                // Restore initial replaces the record; its own Undo goes back to the edit.
                timing_undo_=initial&&r.ok?std::optional<TimingBatchPlan>{}:earlier;
                if (r.undo) merge_timing_undo(timing_undo_,*r.undo);
                note_timing_edit(r.undo);
                timing_data_.batch_preview.reset(); timing_data_.preview.reset();
                if (r.may_have_changed) { timing_data_.snapshot=timings_->capture(); ++timing_data_.capture_revision; }
            }
        } else if (cmd.operation == Command::Operation::timings_save_profile) {
            try {
                if (cmd.profile_path.empty() || !cmd.timing_editor) throw std::runtime_error("Choose timing fields and a profile path");
                auto fresh=timings_->capture(); dc_gpu_identity id{};
                if (!fresh.ok || !identity(id)) throw std::runtime_error(fresh.ok ? "GPU identity unavailable" : fresh.message);
                timing_data_.snapshot=fresh; ++timing_data_.capture_revision;
                write_profile(cmd.profile_path,capture_timing_editor_profile(id,fresh,cmd.timing_editor->fields));
                out.ok=true; out.message="Timing profile saved; loading stages fields for explicit Preview and Apply";
            } catch (const std::exception& error) { out.message=std::string("Timing profile save failed: ")+error.what(); }
        }
        timing_data_.message=out.message; timing_data_.message_ok=out.ok;
        timing_data_.message_source=cmd.operation==Command::Operation::timings_capture_p0?TimingViewData::Source::capture_p0:
            cmd.operation==Command::Operation::timings_preview_batch?TimingViewData::Source::batch_preview:TimingViewData::Source::other;
        // Released 1.9.1 _timings_worker: a later capture clears the induced-load note.
        if (cmd.operation==Command::Operation::timings_capture_p0) timing_data_.capture_note=out.message;
        else if (timing_data_.capture_revision!=filed_revision) timing_data_.capture_note.clear();
        publish(); return out;
    }
public:
    std::optional<BoardCeilingReadback> read_board_ceiling(){
        if(!power_weights_)return {};
        return power_weights_->read_maxwell_power().board_ceiling_readback;
    }
    PowerWeightCapture capture_feedback_state(bool registry){
        PowerWeightCaptureApi capture;capture.evidence=api_.voltage_evidence;
        capture.abi=api_.power_integral.abi;capture.rm=api_.power_integral.rm;
        capture.legacy_feedback=api_.power_integral.legacy_feedback;
        return capture_feedback_firmware(capture,opened_,gpu_,registry);
    }
    PowerWeightCapture capture_board_firmware(bool registry){
        PowerWeightCaptureApi capture;capture.evidence=api_.voltage_evidence;capture.clock_bind=api_.clock_bind;
        return capture_firmware_image(capture,opened_,gpu_,registry);
    }
    PowerWeightCapture capture_weight_state(bool registry, bool clock_only=false, bool timing=false){
        if(!gpu_)throw std::runtime_error("Selected GPU is not open");
        if(clock_only && api_.pascal_clock_capture) return api_.pascal_clock_capture(gpu_,registry);
        if(!clock_only && api_.power_weights.capture) return api_.power_weights.capture(gpu_,registry);
        PowerWeightCaptureApi capture;capture.evidence=api_.voltage_evidence;capture.clock_bind=api_.clock_bind;capture.abi=api_.power_integral.abi;capture.rm=api_.power_integral.rm;
        if(timing&&clock_only) {
            capture.telemetry=api_.telemetry;
            capture.timing_config=[this](dc_gpu* target){
                ClockGatingService reader(api_.clock_gating,target,opened_);
                return reader.read_pascal_memory_config();
            };
        }
        return make_power_weight_capture(std::move(capture),opened_,clock_only)(gpu_,registry);
    }
    explicit Client(CoreApi api,std::unique_ptr<TimingCudaProcess> workload={}) : api_(api),timing_cuda_(std::move(workload)) {}
    void configure_timing_capture_cancellation(std::function<bool()> cancelled) override {timing_capture_cancelled_=std::move(cancelled);}
    void configure_clock_check_cancellation(std::function<bool()> cancelled) override {clock_checks_cancelled_=std::move(cancelled);}
    ~Client() override { close(); }
    PlannerApi planner_api() const override { return api_.planner; }
    void configure_i2c_discovery(std::function<bool()> cancelled, std::function<void(const I2cDiscoveryProgress&)> progress, const std::wstring& cache_path) override {
        discovery_cancelled_=std::move(cancelled); discovery_progress_=std::move(progress); route_cache_path_=cache_path;
    }
    std::vector<Device> enumerate() override {
        std::vector<Device> result; if (!valid()) return result;
        size_t n = 0; dc_status s = api_.enumerate(nullptr, 0, &n);
        if ((s != DC_OK && s != DC_E_BUFFER) || n > 1024) return result;
        std::vector<dc_gpu_entry> entries(n); for (auto& e : entries) e.size = sizeof(e);
        if (n && (api_.enumerate(entries.data(), entries.size(), &n) != DC_OK || n > entries.size())) return result;
        for (size_t i = 0; i < n; ++i) {
            const auto& e = entries[i];
            // The ABI also lists unpaired observations. The selector opens by PCI slot.
            if (e.slot[0] && std::memchr(e.slot, 0, sizeof(e.slot)) &&
                std::memchr(e.name, 0, sizeof(e.name)) && std::memchr(e.uuid, 0, sizeof(e.uuid)))
                result.push_back({e.slot, e.name, e.uuid});
        }
        return result;
    }
    bool open(const std::string& slot, std::string& error) override {
        VoltagePolicyAvailability failure{};
        return open_target(slot,error,failure);
    }
    bool open_target(const std::string& slot,std::string& error,VoltagePolicyAvailability& failure) {
        failure=VoltagePolicyAvailability::invalid;
        close(); if (gpu_) { error="Owned control recovery must finish before changing GPU"; return false; }
        if (!valid()) { error = "The core interface is incomplete or incompatible"; return false; }
        if (slot.empty()) {error="Empty GPU slot";return false;}
        if (api_.open(slot.c_str(), &gpu_) != DC_OK || !gpu_) {failure=VoltagePolicyAvailability::transient;error="Could not open selected GPU";return false;}
        opened_.size = sizeof(opened_);
        const auto identity_status=retry(api_.identity,gpu_,&opened_);
        if(identity_status!=DC_OK){
            failure=identity_status==DC_E_ARGUMENT?VoltagePolicyAvailability::invalid:VoltagePolicyAvailability::transient;
            error="Could not read selected GPU identity";close();return false;
        }
        if(opened_.size!=sizeof(opened_) || !std::memchr(opened_.slot,0,sizeof(opened_.slot)) ||
           opened_.pairing_error[0] || slot!=opened_.slot){
            error="Selected GPU slot or NVAPI/NVML pairing mismatch";close();return false;
        }
        if(!opened_.nvapi_ok && !opened_.nvml_ok){
            failure=VoltagePolicyAvailability::transient;error="Selected GPU providers unavailable";close();return false;
        }
        last_.identity = opened_; last_.connected = true; rail_mode_ = false; last_.rail_mode_known = true; last_.rail_mode_enabled = false; rail_service_ = std::make_unique<RailControls>(api_.rails, gpu_, opened_);
        if (api_.clkdom_flags_set && api_.clkdom_flags && api_.clkdom_flags_set(gpu_, 0, 0) == DC_OK) { bool xoc = true; if (current_xoc(xoc) && !xoc) { last_.xoc_known = true; last_.xoc_enabled = false; } }
        auto i2c_api=api_.i2c;
        i2c_api.discovery_cancelled=discovery_cancelled_;
        i2c_api.discovery_progress=discovery_progress_;
        i2c_api.route_cache_path=route_cache_path_;
        i2c_api.before_clock_acquire=[this](std::string& why) {
            if (!frequency_ || !frequency_->needs_cleanup()) return true;
            if(history_operation_==Command::Operation::i2c_apply||history_operation_==Command::Operation::i2c_reset||history_operation_==Command::Operation::i2c_zero_nct_outputs||history_operation_==Command::Operation::i2c_apply_profile||history_operation_==Command::Operation::apply_catalog_profile)before_full_history("i2c-handover");
            const auto result=release_frequency(); why=result.message; return result.ok;
        };
        i2c_session_ = std::make_unique<I2cSession>(std::move(i2c_api), gpu_, opened_);
        i2c_session_->set_history_callback([this]{before_full_history("i2c");});
        tuning_ = std::make_unique<TuningActions>(api_.tuning, gpu_, opened_);
        frequency_ = std::make_unique<FrequencyLock>(api_.frequency, gpu_, opened_);
        perf_ = std::make_unique<PerfViewService>(api_.perf, gpu_, opened_);
        last_.perf_diagnostics = std::make_shared<PerfViewModel>(perf_->model());
        arbitration_ = std::make_unique<PowerArbitrationService>(api_.arbitration, gpu_, opened_);
        last_.power_arbitration = std::make_shared<PowerArbitrationModel>(arbitration_->model());
        auto weights_api=api_.power_weights;
        if(!weights_api.capture){PowerWeightCaptureApi capture;capture.evidence=api_.voltage_evidence;capture.abi=api_.power_integral.abi;capture.rm=api_.power_integral.rm;weights_api.capture=make_power_weight_capture(std::move(capture),opened_);
            if(!weights_api.create_receipt)weights_api.create_receipt=[](const PowerWeightReceipt& r){create_weight_receipt({},r);};
            if(!weights_api.discover_receipt)weights_api.discover_receipt=[this](const std::string& slot,const std::string& uuid)->std::optional<PowerWeightReceipt>{
                if(auto found=discover_weight_receipt({},slot,uuid))return found;
                if(!weight_receipt_elsewhere({},slot,uuid))return {};
                PowerWeightCaptureApi source;source.evidence=api_.voltage_evidence;source.clock_bind=api_.clock_bind;
                const auto now=capture_firmware_image(std::move(source),opened_,gpu_,true); // works for every generation
                if(!now.windows||now.windows->slot!=slot)return {};
                return move_weight_receipt({},*now.windows,uuid);};
            if(!weights_api.read_receipt)weights_api.read_receipt=[](const std::string& id){return read_weight_receipt({},id);};}
        if(!weights_api.feedback_capture)weights_api.feedback_capture=[this](dc_gpu*,bool registry){return capture_feedback_state(registry);};
        if(!weights_api.firmware_capture){PowerWeightCaptureApi capture;capture.evidence=api_.voltage_evidence;
            capture.clock_bind=api_.clock_bind;
            weights_api.firmware_capture=[capture,opened=opened_](dc_gpu* gpu,bool registry){
                return capture_firmware_image(capture,opened,gpu,registry);
            };}
        if(!weights_api.board_ceiling_evidence)weights_api.board_ceiling_evidence=[this](dc_gpu* gpu){
            BoardCeilingEvidence evidence;
            evidence.role.size=sizeof(evidence.role);
            dc_error error{};error.size=sizeof(error);
            if(!api_.power_constraints)throw std::runtime_error("NVML constraints unavailable");
            if(api_.board_metadata&&api_.board_metadata(gpu,&evidence.role,&error)==DC_OK){
                std::array<dc_policy_row,32> rows{};
                for(auto& row:rows)row.size=sizeof(row);
                PolicyInputs inputs{this,power_statics()};
                uint32_t count=0;
                if(!api_.policy_read||!api_.power||retry(api_.policy_read,gpu,confirm_clamp,this,policy_inputs,&inputs,
                         rows.data(),static_cast<uint32_t>(rows.size()),&count,&error)!=DC_OK||count>rows.size())
                    throw std::runtime_error(error.message[0]?error.message:"Live power policies unavailable");
                evidence.policies.assign(rows.begin(),rows.begin()+count);
            }else{
                const auto legacy=api_.power_integral.legacy_board_info;
                dc_legacy_board_info first{},second{};
                first.size=sizeof(first);second.size=sizeof(second);
                if(!legacy||retry(legacy,gpu,&first,&error)!=DC_OK||retry(legacy,gpu,&second,&error)!=DC_OK||
                   first.policy!=second.policy||first.minimum_mw!=second.minimum_mw||
                   first.rated_mw!=second.rated_mw||first.maximum_mw!=second.maximum_mw)
                    throw std::runtime_error(error.message[0]?error.message:"Stable board INFO unavailable");
                evidence.legacy_info=second;
            }
            int32_t present=0;
            if(retry(api_.power_constraints,gpu,&present,&evidence.nvml_min_mw,&evidence.nvml_max_mw)!=DC_OK||!present)
                throw std::runtime_error("NVML power constraints unavailable");
            uint32_t limit_mw=0;
            present=0;
            if(api_.power_read_nvml&&retry(api_.power_read_nvml,gpu,&present,&limit_mw)==DC_OK&&present)
                evidence.nvml_limit_mw=limit_mw;
            if(!identity(evidence.adapter))throw std::runtime_error("Board ceiling adapter changed");
            return evidence;
        };
        power_weights_=std::make_unique<PowerWeightsService>(std::move(weights_api),gpu_,opened_);
        last_.power_weights=std::make_shared<PowerWeightsData>(power_weights_->state());
        power_integral_ = std::make_unique<PowerIntegralService>(api_.power_integral, gpu_, opened_);
        last_.power_integral = std::make_shared<PowerIntegralData>(power_integral_->data());
        voltage_policy_ = std::make_unique<VoltagePolicyService>(api_.voltage_policy, gpu_, opened_);
        last_.voltage_policies = std::make_shared<VoltagePolicyData>(voltage_policy_->state());
        power_saving_=std::make_unique<PowerSavingService>(api_.power_saving,gpu_,opened_);
        clock_gating_=std::make_unique<ClockGatingService>(api_.clock_gating,gpu_,opened_);
        last_.power_saving=std::make_shared<PowerSavingData>(power_saving_->state());
        last_.clock_gating=std::make_shared<ClockGatingData>(clock_gating_->state());
        auto tables_api=api_.voltage_tables;
        if(!tables_api.offsets_api.capture){tables_api.offsets_api.transport=api_.voltage_limits;tables_api.offsets_api.capture=make_voltage_offsets_capture(api_.voltage_evidence,opened_);}
        if(!tables_api.scaffold_read)
            tables_api.scaffold_read=make_voltage_scaffold_provider(api_.voltage_evidence,opened_);
        voltage_tables_=std::make_unique<VoltageTablesService>(std::move(tables_api),gpu_,opened_);
        auto limits_api=api_.voltage_limits;
        // Keep explicitly injected providers for tests/experiments. Production
        // creates a new target-bound read-only provider for each opened session.
        if(!limits_api.equation_evidence)
            limits_api.equation_evidence=make_voltage_equation_provider(api_.voltage_evidence,opened_);
        voltage_limits_=std::make_unique<VoltageLimitsService>(std::move(limits_api),gpu_,opened_);
        last_.voltage_tables=std::make_shared<VoltageTablesData>(voltage_tables_->state());
        last_.voltage_limits=std::make_shared<VoltageLimitsData>(voltage_limits_->state());
        error.clear(); return true;
    }
    bool auxiliary_cleanup_needed()const override{return clock_test_recovery_domain()||(timing_cuda_&&timing_cuda_->pending())||(power_saving_&&power_saving_->has_owned_requests())||(clock_gating_&&clock_gating_->needs_cleanup());}
    ActionResult prepare_close() override {
        if (clock_test_recovery_domain()) { auto restored = restore_clock_test(); if (!restored.ok) return restored; }
        if(timing_cuda_&&timing_cuda_->pending()){const auto result=release_timing_capture_resources();if(!result.ok)return result;}
        if(power_saving_&&power_saving_->has_owned_requests()){
            const auto result=power_saving_->release_owned();last_.power_saving=std::make_shared<PowerSavingData>(power_saving_->state());
            if(!result.ok||power_saving_->has_owned_requests()){ActionResult out;out.message=result.message+"; owned requests still require release";out.may_have_changed=result.may_have_changed;return out;}
        }
        if(clock_gating_&&clock_gating_->needs_cleanup()){
            const auto result=clock_gating_->close();last_.clock_gating=std::make_shared<ClockGatingData>(clock_gating_->state());
            if(!result.ok||clock_gating_->needs_cleanup()){ActionResult out;out.message=result.message+"; owned requests still require release";out.may_have_changed=result.may_have_changed;return out;}
        }
        if (timings_ && timings_->pending()) { ActionResult r; r.message="Timing helper is still running; keeping the session open until its exit is confirmed"; return r; }
        if(timing_owner_!=TimingOwner::none){const auto result=release_timing_hold();if(!result.ok)return result;}
        if (i2c_session_ && i2c_session_->owned()) { auto result=i2c_session_->release(); last_.i2c=i2c_session_->data(); if (!result.ok) return result; }
        if (tuning_ && tuning_->state().maintenance_needed()) { const auto result=release_hold(); if (!result.ok) return result; }
        if (frequency_ && frequency_->needs_cleanup()) return release_frequency();
        ActionResult result; result.ok=true; return result;
    }
    bool maintenance_needed() const override {
        if(timing_cuda_&&timing_cuda_->pending())return true;
        if (timings_ && timings_->pending()) return true;
        if (!tuning_) return false;
        const auto s=tuning_->state(); return s.owned || s.headroom || s.recovery;
    }
    bool timing_exit_pending() const override { return (timing_cuda_&&timing_cuda_->pending())||(timings_&&timings_->pending()); }
    std::optional<TuningState> tuning_state() const override { return tuning_ ? tuning_->state() : TuningState{}; }
    std::optional<FrequencyLockData> frequency_state() const override { return frequency_ ? frequency_->data() : FrequencyLockData{}; }
    ActionResult maintain() override {
        ActionResult out; out.ok=true; if (!maintenance_needed()) return out;
        if(timing_cuda_&&timing_cuda_->pending()){
            const auto stopped=timing_cuda_->stop(0,20);timing_data_.capture_workload_pending=timing_cuda_->pending();
            last_.timings=std::make_shared<TimingViewData>(timing_data_);
            if(timing_data_.capture_workload_pending){out.ok=false;out.message=stopped.message+"; waiting for owned CUDA worker exit";return out;}
        }
        if (timings_ && timings_->pending()) { out.ok=false; out.message="Waiting for timing helper exit; further operations are blocked"; return out; }
        if(!tuning_)return out;
        const auto r=tuning_->maintain(); last_.tuning=tuning_->state();
        out.ok=r.ok; out.may_have_changed=r.may_have_changed; out.message=r.message; return out;
    }
    std::optional<I2cViewData> i2c_state() const override {
        if (!i2c_session_) return I2cViewData{};
        auto state=i2c_session_->data();
        if (i2c_session_->owned() && !state.clock_owned && !state.status.owned) state.status.recovery_pending=true;
        return state;
    }
    void close() override {
        if (!prepare_close().ok) return;
        clock_monitor_.reset(); clock_architecture_.reset(); clock_architecture_attempted_ = false; hold_architecture_attempted_ = false;
        offset_checks_.clear(); clock_driver_.clear(); clock_vbios_.clear(); verified_xoc_request_mw_.reset(); nominal_board_only_ = false;
        clear_power_capture_error();
        clock_step_measured_ = false; clock_step_khz_ = 0; clock_sample_ = 0;
        timing_backup_token_.clear();timing_backup_path_.clear();timings_.reset(); timing_transport_.reset(); timing_undo_.reset(); timing_data_={};
        timing_owner_=TimingOwner::none;
        tuning_.reset();
        frequency_.reset();
        perf_.reset();
        arbitration_.reset();
        power_weights_.reset();
        displayed_clock_image_.clear();
        power_integral_.reset();
        voltage_policy_.reset();
        power_saving_.reset();clock_gating_.reset();
        voltage_tables_.reset(); voltage_limits_.reset();
        i2c_session_.reset(); rail_service_.reset(); rail_mode_ = false; if (gpu_ && api_.close) api_.close(gpu_); gpu_ = nullptr; opened_ = {}; last_ = {}; undo_.clear();
    }
    void set_live_readouts(bool shown) override { live_readouts_ = shown; }
    void set_policy_readouts(bool open) override { policy_readouts_ = open; }
    LiveData read(bool details) override { return read_session(details, false); }
    LiveData rediscover_capabilities() override { return read_session(true, true); }
    LiveData read_session(bool details, bool rediscover) {
        if(power_saving_)last_.power_saving=std::make_shared<PowerSavingData>(power_saving_->state());
        if(clock_gating_)last_.clock_gating=std::make_shared<ClockGatingData>(clock_gating_->state());
        if (voltage_tables_) last_.voltage_tables=std::make_shared<VoltageTablesData>(voltage_tables_->state());
        if (voltage_limits_) last_.voltage_limits=std::make_shared<VoltageLimitsData>(voltage_limits_->state());
        if (voltage_policy_) last_.voltage_policies = std::make_shared<VoltagePolicyData>(voltage_policy_->state());
        if (power_integral_) last_.power_integral = std::make_shared<PowerIntegralData>(power_integral_->data());
        if (tuning_) last_.tuning=tuning_->state();
        if (frequency_) last_.frequency=details ? frequency_->read() : frequency_->data();
        last_.hold_available=api_.tuning.lock && api_.tuning.unlock && api_.tuning.identity && api_.tuning.vf_set && api_.tuning.vf_clear && api_.tuning.vf_status && api_.tuning.clock_status && api_.tuning.recovery_pending && api_.tuning.recover;
        last_.reset_controls_available=api_.reset_all && api_.tuning.vf_status && api_.tuning.clock_status;
        last_.timings=std::make_shared<TimingViewData>(timing_data_);
        if (i2c_session_) last_.i2c=i2c_session_->data();
        if (!gpu_) { last_.max_it={}; last_.max_it_available=false; last_.status = valid() ? "No GPU selected" : "The core interface is incomplete or incompatible"; clock_tick(nullptr); return last_; }
        dc_gpu_identity id{}; if (!identity(id)) { last_.original_board_power_range.reset(); last_.max_it={}; last_.max_it_available=false; last_.connected = false; last_.status = "GPU identity read failed or changed"; clock_tick(nullptr); return last_; }
        // Only the explicit capability refresh releases this adapter's cached
        // discoveries and rearms its bounded read retries.
        if (rediscover) {
            invalidate_discovery();
            if (api_.refresh_capabilities) api_.refresh_capabilities(gpu_, nullptr);
        }
        if (details || !clock_architecture_attempted_) {
            clock_architecture_attempted_ = true;
            uint32_t architecture = 0;
            if (retry(api_.i2c.architecture, gpu_, &architecture) == DC_OK && architecture) clock_architecture_ = architecture;
            last_.clock_architecture = clock_architecture_;
        }
        if (live_readouts_ && (details || !hold_architecture_attempted_)) {
            // Python hold_headroom_architecture: a generation answer from the core,
            // never a driver or device identity. A backend without it is False.
            // Only the Classic Clocks menu shows it: Focused makes no such read.
            hold_architecture_attempted_ = true; int32_t supported = -1;
            if (!api_.hold_architecture) last_.hold_headroom_architecture = false;
            else if (retry(api_.hold_architecture, gpu_, &supported) == DC_OK && (supported == 0 || supported == 1)) last_.hold_headroom_architecture = supported == 1;
        }
        last_.connected = true; last_.identity = id; last_.status.clear(); bool xoc_state = false; if (current_xoc(xoc_state)) { last_.xoc_known = true; last_.xoc_enabled = xoc_state; }
        dc_telemetry t{}; t.size = sizeof(t);
        if (retry(api_.telemetry, gpu_, &t) == DC_OK) { last_.telemetry = t; last_.telemetry_valid = true; last_.telemetry_error.clear(); }
        else { last_.telemetry_valid = false; last_.telemetry_error = "Telemetry unavailable"; }
        dc_mem_offset_scale scale{}; const bool scale_ok = api_.scale && retry(api_.scale, gpu_, &scale) == DC_OK && scale.scale && api_.step;
        const uint32_t step = scale_ok ? api_.step(gpu_) : 0;
        for (auto control : {ControlId::core, ControlId::memory}) {
            auto& c = last_.controls[index(control)]; dc_offset_range r{};
            const bool mem = control == ControlId::memory; auto s = retry(api_.range, gpu_, mem ? 2u : 0u, &r);
            if (s == DC_OK && r.present && (!mem || (scale_ok && step))) {
                double div = mem ? scale.scale : 1; c.availability = Availability::available;
                c.current = r.current / div; c.low = r.low / div; c.high = r.high / div; c.stock = 0;
                c.unit = mem ? scale.unit : "MHz"; c.step = mem ? std::optional<double>(step / div) : std::nullopt;
                c.writable = api_.set_offset && (mem || (api_.clock_step &&
                    ((clock_architecture_ && *clock_architecture_ >= 1 && *clock_architecture_ <= 3) ||
                     (api_.snapshot && api_.apply_deltas && api_.curve && api_.curve_layout))));
                c.stock_writable = c.writable; c.detail.clear();
            } else failure(c, !api_.range || (mem && (!api_.scale || !api_.step)), "Fresh offset range or scale unavailable");
        }
        auto& fan = last_.controls[index(ControlId::fan)]; dc_fan_state fs{}; fs.size = sizeof(fs); dc_fan_capabilities fc{}; fc.size = sizeof(fc);
        last_.fan_requests.reset();
        const bool fan_caps_ok = retry(api_.fan_caps, gpu_, &fc) == DC_OK;
        if (fan_caps_ok) fan.stock_writable = fc.automatic && api_.fan_reset;
        if (retry(api_.fan_state, gpu_, &fs) == DC_OK && fan_caps_ok && fs.count && fs.count <= 32) {
            last_.fan_requests = fs;
            fan.availability = Availability::available; bool mixed = false;
            for (uint32_t i = 1; i < fs.count; ++i) if (fs.fans[i].level != fs.fans[0].level || fs.fans[i].policy != fs.fans[0].policy || fs.fans[i].manual != fs.fans[0].manual) mixed = true;
            if (mixed) fan.current.reset(); else fan.current = fs.fans[0].level;
            fan.low = fc.min; fan.high = fc.max; fan.unit = "%"; fan.writable = fc.manual && api_.fan_set && api_.fan_restore; fan.detail = mixed ? "Mixed fan requests or policies" : "";
        } else failure(fan, !api_.fan_state || !api_.fan_caps, "Fan request unavailable");
        auto& boost = last_.controls[index(ControlId::boost)]; int32_t v = 0;
        if (retry(api_.boost, gpu_, &v) == DC_OK) { boost.availability = Availability::available; boost.current = v; boost.low = 0; boost.high = 100; boost.unit = "%"; boost.writable = api_.boost_set != nullptr; boost.stock_writable = boost.writable; boost.detail.clear(); }
        else failure(boost, !api_.boost, "Voltage boost unavailable");
        dc_capabilities caps{}; caps.size = sizeof(caps); dc_cl_statics st{}; st.size = sizeof(st);
        last_.timing_top_memory_mhz.reset();
        const bool capabilities_read = api_.capabilities && retry(api_.capabilities, gpu_, &caps) == DC_OK;
        if (capabilities_read) {
            if(caps.mem_clock_count && caps.mem_clock_count<=512) last_.timing_top_memory_mhz=*std::max_element(caps.mem_clocks,caps.mem_clocks+caps.mem_clock_count);
            // GPU.static mem_div/mem_type; a failed capability read keeps the established values.
            if ((caps.present & DC_C_MEM_DIV) && caps.mem_div) last_.memory_divisor = caps.mem_div; else last_.memory_divisor.reset();
            last_.memory_type = std::memchr(caps.mem_type, 0, sizeof(caps.mem_type)) && caps.mem_type[0] ? caps.mem_type : "unknown";
            if (caps.present & DC_C_PL_MIN) { st.pl_min_state = DC_CL_STATIC_VALUE; st.pl_min_mw = caps.pl_min_mw; }
            if (caps.present & DC_C_PL_MAX) { st.pl_max_state = DC_CL_STATIC_VALUE; st.pl_max_mw = caps.pl_max_mw; }
            if (caps.present & DC_C_PL_DEF) { st.pl_def_state = DC_CL_STATIC_VALUE; st.pl_def_mw = caps.pl_def_mw; }
        }
        auto& power = last_.controls[index(ControlId::power)];
        if (details) last_.original_board_power_range.reset();
        const bool legacy_nominal = pre_pascal_architecture();
        // Use the same runtime bounds for the slider and Apply. The global
        // XOC ceiling does not establish an extended route on this adapter.
        bool bounds_unsupported = legacy_nominal ? !nominal_power_api() : !power_bounds_api();
        bool nvml_bounds_transient = false;
        auto bounds = legacy_nominal ? read_nominal_nvml_bounds(nullptr, &nvml_bounds_transient) :
            power_bounds_api() ? read_board_power_bounds(st, &bounds_unsupported) : std::nullopt;
        if (legacy_nominal && !bounds) bounds_unsupported = !nvml_bounds_transient;
        if (!legacy_nominal && !details && nominal_board_only_ && bounds && bounds->xoc)
            bounds = read_board_power_bounds(st, &bounds_unsupported, PowerRange::nominal);
        last_.xoc_power_range_note = bounds ? xoc_power_range_note(*bounds) : std::string();
        power.stock_writable = false;
        if (bounds) {
            power.low = bounds->low_mw / 1000.0;
            power.high = bounds->high_mw / 1000.0;
            power.stock_writable = st.pl_def_state == DC_CL_STATIC_VALUE && bounds->contains(st.pl_def_mw);
        } else if (bounds_unsupported) {
            power.low.reset();
            power.high.reset();
        }
        // Python refresh_power_policies: while Classic's Power policies section is
        // open, an ordinary poll re-reads the table rows it already shows, at most
        // once a second. Focused, a closed section or an unread table makes no read.
        const auto policy_now = std::chrono::steady_clock::now();
        const bool policy_refresh = !details && policy_readouts_ && live_readouts_ && !last_.power_policies.empty()
            && (!last_policy_capture_ || policy_now - *last_policy_capture_ >= std::chrono::seconds(1));
        // One deferred recapture after a transient read also lets Focused recover.
        const bool power_retry_due = power_capture_retry_at_ && policy_now >= *power_capture_retry_at_;
        if (const auto board_request = legacy_nominal ? read_nvml_board_request() : read_board_request(st)) {
            power.availability = Availability::available; power.current = *board_request / 1000.0; power.unit = "W";
            if (details || policy_refresh || power_retry_due) { PowerSnapshot captured; std::string reason; bool captured_ok = false;
                auto capture_failure = PowerCaptureFailure::other;
                last_policy_capture_ = policy_now;
                dc_current_row currents[32]{}; uint32_t current_count = 0; bool current_answered = false;
                if ((power_capture_api() || (legacy_nominal && nominal_power_api())) &&
                    api_.lock(gpu_) == DC_OK) {
                    captured_ok = power_capture(captured, reason, true, &capture_failure);
                    if (captured_ok && !captured.nominal_only && api_.current_limits) {
                        for (int attempt = 0; attempt < 2; ++attempt) { for (auto& row : currents) { row = {}; row.size = sizeof(row); } current_count = 0;
                            if (api_.current_limits(gpu_, confirm_clamp, this, currents, 32, &current_count) == DC_OK && current_count > 0 && current_count <= 32) { current_answered = true; break; }
                        }
                    }
                    api_.unlock(gpu_);
                }
                else reason = "Power policy interfaces or lock unavailable";
                if (captured_ok) { power.writable = true;
                    clear_power_capture_error();
                    nominal_board_only_ = captured.nominal_only.has_value();
                    if (captured.nominal_only) {
                        bounds = captured.nominal_only;
                        power.low = bounds->low_mw / 1000.0;
                        power.high = bounds->high_mw / 1000.0;
                        power.stock_writable = st.pl_def_state == DC_CL_STATIC_VALUE && bounds->contains(st.pl_def_mw);
                    }
                    if(details) refresh_original_board_power_range(captured.rows);
                    const auto previous_policies = last_.power_policies;
                    last_.power_policies.clear();
                    unsigned candidates = 0; uint32_t candidate_id = 0;
                    if (current_answered) for (uint32_t i = 0; i < current_count; ++i) {
                        const auto& current = currents[i]; if (!std::memchr(current.label, 0, sizeof(current.label)) || std::strcmp(current.label, "Core current") != 0) continue;
                        const auto it = std::find_if(captured.rows.begin(), captured.rows.end(), [&](const dc_policy_row& row) { return row.policy == current.policy && row.channel == current.channel && row.unit == 1 && row.named_current && row.consistent && row.minimum == current.minimum_ma && row.maximum == current.maximum_ma && row.requested == current.requested_ma; });
                        if (it != captured.rows.end()) { ++candidates; candidate_id = current.policy; }
                    }
                    for (const auto& row : captured.rows) { PowerPolicy policy{}; policy.id = row.policy; policy.label = "Policy " + std::to_string(row.policy); policy.named_current = row.named_current != 0; policy.binding = policy_binding(row);
                        policy.channel=row.channel;policy.policy_type=row.type;
                        if(row.unit==1 && row.consistent && row.value>=0)policy.observed_amps=row.value/1000.0;
                        if(row.unit==1 && row.consistent && row.limit>=0)policy.limit_amps=row.limit/1000.0;
                        if(row.unit==0 && row.consistent && row.value>=0)policy.observed_watts=row.value/1000.0;
                        if(row.unit==0 && row.consistent && row.limit>=0)policy.limit_watts=row.limit/1000.0;
                        for (size_t pin = 0; pin < captured.pin_ids.size(); ++pin) if (captured.pin_ids[pin] == row.policy) policy.pinned = captured.pin_values[pin] / 1000.0;
                        if (current_answered) policy.core_current = candidates == 1 && candidate_id == row.policy;
                        else if (row.named_current && row.unit == 1 && row.consistent) { auto old = std::find_if(previous_policies.begin(), previous_policies.end(), [&](const PowerPolicy& p) { return p.id == row.policy && p.binding == policy.binding && p.core_current; }); policy.core_current = old != previous_policies.end(); }
                        if (policy.core_current) policy.label = "Core current (NVVDD)"; policy.state.availability = Availability::available; policy.state.current = row.requested / 1000.0; policy.state.low = row.minimum / 1000.0; policy.state.high = row.maximum / 1000.0; policy.state.stock = row.default_value / 1000.0; policy.state.unit = row.unit == 0 ? "W" : row.unit == 1 ? "A" : "unknown"; policy.state.step = 0.001; policy.state.writable = !row.board && row.consistent && (row.writable || row.named_current) && (row.unit == 0 || row.unit == 1); policy.state.stock_writable = policy.state.writable && row.default_value >= row.minimum && row.default_value <= row.maximum; policy.state.detail = row.board ? "Board request is controlled separately" : !row.consistent ? "Policy record is inconsistent" : derived_named(row) ? "Derived by the driver from the board request; above its reported maximum" : "Configured policy request"; last_.power_policies.push_back(std::move(policy)); }
                } else {
                    const bool transient = capture_failure == PowerCaptureFailure::transient_table ||
                                           capture_failure == PowerCaptureFailure::transient_nominal;
                    if (details || power_retry_due || transient)
                        set_power_capture_error(reason, transient && (details || policy_refresh));
                    for (auto& policy : last_.power_policies) { policy.state.availability = Availability::transient; policy.state.detail = reason; }
                }
            }
            // A configured board reading alone cannot refresh the policy snapshot needed for Undo.
            if (!power_capture_error_.empty()) {
                power.availability = Availability::transient;
                power.detail = power_capture_error_;
            } else if (bounds) {
                power.detail = "Current power request range: " + bounds->description();
                if (nominal_board_only_) power.detail += ". NVML controls the board request. Individual power policies are unavailable.";
                if (!bounds->contains(*board_request)) power.detail += ". The configured request is outside the writable range.";
            } else {
                failure(power, bounds_unsupported, bounds_unsupported ? "Hardware power request bounds unavailable"
                                                                     : "Hardware power request bounds temporarily unreadable");
            }
            if (st.pl_def_state == DC_CL_STATIC_VALUE) power.stock = st.pl_def_mw / 1000.0;
        } else {
            failure(power, !api_.power || bounds_unsupported, "Configured power request unavailable");
            if (details || policy_refresh) for (auto& policy:last_.power_policies) {
                policy.state.availability=Availability::transient;
                policy.state.detail="Coupled power/current readback unavailable; showing last request";
            }
        }
        last_.nvml_power_min_w.reset();
        last_.nvml_power_max_w.reset();
        int32_t constraints_present = 0;
        uint32_t low_mw = 0, high_mw = 0;
        if (api_.power_constraints &&
            api_.power_constraints(gpu_, &constraints_present, &low_mw, &high_mw) == DC_OK && constraints_present) {
            last_.nvml_power_min_w = low_mw / 1000.0;
            last_.nvml_power_max_w = high_mw / 1000.0;
        }
        int32_t has = 0; uint32_t mw = 0; if (retry(api_.enforced_power, gpu_, &has, &mw) == DC_OK && has) last_.enforced_power_w = mw / 1000.0; else last_.enforced_power_w.reset();
        // Python native_power_limit_for_ui on every refresh_control, one read-only
        // try; only Classic shows it, so Focused makes no such read. Unread or
        // failed is unknown (Python: "unavailable"), never the last value.
        last_.native_power_limit_w.reset();
        if (live_readouts_ && api_.native_power) {
            dc_cl_statics native_st = st; int32_t native_has = 0; uint32_t native_mw = 0; size_t native_needed = 0;
            if (api_.native_power(gpu_, &native_st, &native_has, &native_mw, nullptr, 0, &native_needed) == DC_OK && native_has == 1 && native_mw < 0xFFFFFFFFu)
                last_.native_power_limit_w = native_mw / 1000.0;
        }
        // Ordinary session polls stop while paused. The core owns the retry
        // deadline and budget; only a recovered read needs new control rows.
        int32_t clocks_changed = 0;
        const bool clocks_recovered = !details && api_.clock_retry &&
            api_.clock_retry(gpu_, 0, 0.0, &clocks_changed) == DC_OK && clocks_changed == 1;
        read_advanced(details || clocks_recovered);
        const bool pascal_curve_refresh = details && clock_architecture_ == 4u;
        if (details) {
            last_.pascal_p0_nvvdd_effective_mv.reset();
            read_rails(pascal_curve_refresh ? &last_.pascal_p0_nvvdd_effective_mv : nullptr);
        }
        if (tuning_) {
            // The voltage ceiling leaves out a raise that is not the user's, so it is worked out again when the marker names another one.
            const auto outside = [&] { const auto marker = tuning_->state().marker; const auto* raise = marker.outside(); return raise ? std::optional<HeadroomRaise>(*raise) : std::nullopt; };
            const auto before = outside(); const bool changed = tuning_->check_marker(); const auto after = outside();
            if (changed || before.has_value() != after.has_value() || (after && !after->same_limits(*before))) read_rails(nullptr);
            last_.tuning = tuning_->state();
        }
        // Python refresh_rail_live every tick; the limits listing and boost only
        // with the full read. Display only: no request or preflight uses it.
        // Only Classic shows these live readouts. Focused can read NVVDD with the
        // Pascal curve details when the editable limits did not report it.
        // A readout kept from an earlier Classic read is marked stale until Classic reads again.
        auto* missing_pascal_cap = pascal_curve_refresh && !last_.pascal_p0_nvvdd_effective_mv
            ? &last_.pascal_p0_nvvdd_effective_mv : nullptr;
        if (rail_service_ && live_readouts_) {
            last_.rail_readouts = rail_service_->readouts(details, missing_pascal_cap);
        } else {
            if (last_.rail_readouts) for (auto& readout : *last_.rail_readouts) readout.stale = true;
            // A read-only NVVDD cap can be available without the editable rail limits.
            if (rail_service_ && missing_pascal_cap) rail_service_->readouts(false, missing_pascal_cap);
        }
        if (details) {
            dc_vf_delta_snapshot snapshot{}; std::vector<dc_vf_point> points; std::string why; uint32_t curve_step = 0; int32_t measured = 0;
            if (api_.lock && api_.unlock && api_.lock(gpu_) == DC_OK) {
                dc_vf_layout captured_layout{};
                const bool complete = curve_table(snapshot, points, why, &captured_layout);
                const bool grid = retry(api_.clock_step, gpu_, &curve_step, &measured) == DC_OK && curve_step; uint32_t max_rise = 0; if (retry(api_.max_rise, gpu_, &max_rise) != DC_OK) max_rise = 0;
                if (grid) { clock_step_khz_ = curve_step; clock_step_measured_ = measured != 0; }
                last_.curve_layout = complete ? captured_layout : dc_vf_layout{};
                api_.unlock(gpu_);
                dc_request_envelopes limits{}; limits.size = sizeof(limits); bool envelope = api_.envelopes && api_.envelopes(&limits) == DC_OK && limits.max_abs_delta_khz > 0;
                if (complete) { last_.curve_max_abs_delta_khz = envelope ? limits.max_abs_delta_khz : 0; last_.curve_model_max_rise_khz = max_rise; last_.curve = std::move(points); last_.curve_error.clear(); last_.curve_step_khz = grid ? curve_step : 0; last_.curve_freq_div = snapshot.freq_div; last_.curve_writable = api_.apply_deltas && envelope && grid; last_.curve_reset_writable = api_.apply_deltas && api_.reset_curve; }
                else { last_.curve.clear(); last_.curve_error = why; last_.curve_writable = false; last_.curve_reset_writable = false; last_.curve_step_khz = 0; last_.curve_freq_div = 0; last_.curve_max_abs_delta_khz = 0; last_.curve_model_max_rise_khz = 0; }
            } else { last_.curve.clear(); last_.curve_error = "Could not lock GPU for curve"; last_.curve_writable = false; last_.curve_reset_writable = false; last_.curve_step_khz = 0; last_.curve_freq_div = 0; last_.curve_max_abs_delta_khz = 0; last_.curve_model_max_rise_khz = 0; }
        }
        if (details) {
            // Detailed reads capture the reversible power policies and curve. Reuse
            // their result between details refreshes and recapture on every action.
            // The active maximum (the XOC limit with XOC on), or a configured request above it: Max it never lowers one.
            uint32_t board_target = 0; std::string board_note;
            if (bounds) {
                const int64_t configured = power.availability == Availability::available && power.current ? std::llround(*power.current * 1000) : 0;
                board_target = static_cast<uint32_t>(std::max<int64_t>(bounds->high_mw, configured));
                board_note = configured > bounds->high_mw ? "configured request kept" : bounds->xoc ? "XOC limit" : "normal maximum";
            }
            last_.max_it = discover_max_it(last_, fs, fc, capabilities_read ? &caps : nullptr, board_target,
                                           api_.planner.ramp && api_.planner.predict);
            last_.max_it.board_note = board_note;
            if (last_.max_it.ready() && !maintenance_needed()) {
                std::string hold_unavailable;
                if (max_hold_ready(last_.max_it.reason, hold_unavailable, true)) drop_max_hold(last_.max_it, hold_unavailable);
            }
            last_.max_it_available = last_.max_it.ready();
        }
        clock_tick(last_.telemetry_valid ? &t : nullptr);
        // Only Classic's Clock offsets rows show the pairing: Focused makes no
        // such call and keeps the last pairing.
        if (live_readouts_) clock_domain_pairing();
        last_.undo_available =!undo_.empty(); last_.undo_metadata_only=!undo_.empty()&&undo_.back().annotation&&undo_.back().group.empty()&&undo_.back().completed.empty(); last_.undo_label = last_.undo_metadata_only ? "Undo power labels" : undo_.empty() ? "" : std::string("Undo ") + (undo_.back().max_hold_only ? (undo_.back().manual_hold ? "V/F hold" : "Max it V/F hold") : undo_.back().curve_entry ? "V/F curve" : undo_.back().advanced_entry ? "advanced offset" : undo_.back().rail_entry ? "rail limit" : label(undo_.back().control)); return last_;
    }
    ActionResult execute(const Command& cmd) override {
        const bool outer=history_depth_++==0;
        if(outer){history_warning_.clear();history_backup_notice_.clear();history_attempted_=false;history_operation_=cmd.operation;history_annotations_=cmd.annotation_snapshot;history_suppressed_=cmd.operation==Command::Operation::undo;history_group_.reset();}
        struct End{Client& c;bool outer;~End(){--c.history_depth_;if(outer){c.history_group_.reset();c.history_suppressed_=false;}}}end{*this,outer};
        ActionResult out;try{out=execute_body(cmd);}catch(const HistoryFailure& failure){out.message=failure.what();}
        if(outer&&!history_backup_notice_.empty()){if(!out.message.empty())out.message+="; ";out.message+=history_backup_notice_;}
        if(outer&&!history_warning_.empty()){if(!out.message.empty())out.message+="; ";out.message+=history_warning_;}return out;
    }
    ActionResult execute_body(const Command& cmd) {
        if(cmd.operation!=Command::Operation::undo||undo_.empty()||!undo_.back().annotation)
            return execute_request(cmd);
        const auto position=undo_.size()-1;
        const auto annotation=undo_.back().annotation;
        const bool hardware=!undo_.back().group.empty()||!undo_.back().completed.empty();
        // UI restoration is independent of hardware recovery. Keep the immutable
        // plan locally while hardware Undo may consume or retain its aggregate.
        undo_.back().annotation.reset();ActionResult result;
        if(hardware){try{result=execute_request(cmd);}catch(const std::exception& e){result.message=e.what();}}
        else {undo_.pop_back();result.ok=true;result.message="No hardware requests to restore";}
        try {
            result.annotation_effect=qualify_policy_annotation_effect(annotation,PolicyAnnotationPhase::undo,annotation_capture());
            result.message+="; qualified power-label Undo queued for UI commit";
        }catch(const std::exception& e){
            if(undo_.size()>position)undo_[position].annotation=annotation;
            else {auto saved=std::make_unique<Undo>();saved->control=ControlId::count;saved->annotation=annotation;remember(*saved);}
            result.ok=false;result.message+=std::string("; power-label Undo retained: ")+e.what();
        }
        return result;
    }
    ActionResult pascal_clock_action(const Command& cmd) {
        ActionResult result;
        const bool prepare = cmd.operation == Command::Operation::pascal_clock_prepare;
        last_.firmware_rail_clamps.clear();
        const auto reviewed_owner = last_.pascal_clock_active_receipt;
        last_.pascal_clock_active_receipt.clear();
        last_.pascal_clock_original_receipt.clear();
        last_.pascal_clock_availability = Availability::transient;
        try {
            if (prepare && (!cmd.enabled || !cmd.pascal_clock_edits || cmd.pascal_clock_edits->empty()))
                throw std::runtime_error("Unlock controls and review at least one changed clock field");
            if (prepare && (!last_.pascal_clock_fresh || displayed_clock_image_.empty()))
                throw std::runtime_error("Read the current clock table first");

            const bool timing_read = cmd.operation == Command::Operation::pascal_timing_read;
            const bool timing_edit = prepare && std::any_of(cmd.pascal_clock_edits->begin(),cmd.pascal_clock_edits->end(),
                [](const auto& edit){return pascal_timing_field(edit.domain)!=nullptr;});
            const auto reviewed=last_.power_weights?last_.power_weights->receipt:nullptr;
            const bool inherits_timing=prepare && reviewed && reviewed->id==reviewed_owner &&
                receipt_timing_sample(*reviewed,PascalTimingPhase::applied).has_value();
            auto c = capture_weight_state(prepare, true, timing_read || timing_edit || inherits_timing);
            if (timing_edit) {
                const auto& reviewed_table=last_.pascal_clocks;
                if (!reviewed_table || !reviewed_table->timing_sample)
                    throw std::runtime_error("Read P0 BIOS timings and review the available fields before applying changes.");
                if (!c.timing_sample) {
                    const auto reason = c.timing_sample_message.empty() ? "A stable P0 timing sample is unavailable." : c.timing_sample_message;
                    throw std::runtime_error(reason + " Read P0 BIOS timings again before applying changes.");
                }
                const auto& expected = *reviewed_table->timing_sample;
                const auto& actual = *c.timing_sample;
                if (actual.memory_mhz != expected.memory_mhz)
                    throw std::runtime_error("The P0 memory clock changed since review. Read P0 BIOS timings again.");
                if ((actual.present & expected.present) != expected.present)
                    throw std::runtime_error("A reviewed CONFIG word is unavailable or unstable. Read P0 BIOS timings again and review the available fields.");
                if (!matches_pascal_timing(actual,expected))
                    throw std::runtime_error("A P0 controller timing word changed since review. Read P0 BIOS timings again.");
                for (const auto& edit:*cmd.pascal_clock_edits)
                    if(pascal_timing_field(edit.domain) && edit.timing_sample!=reviewed_table->timing_sample)
                        throw std::runtime_error("The reviewed P0 timing differs from the request");
            }
            if (!clock_override_architecture(c.identity.architecture))
                throw VoltageEquationEvidenceError("No firmware clock override layout for this architecture", VoltagePolicyAvailability::unsupported);
            if (c.identity.slot != opened_.slot ||
                std::string(c.adapter.uuid) != opened_.uuid)
                throw std::runtime_error("The clock table must belong to the selected GPU");
            if (c.image_availability != VoltagePolicyAvailability::available)
                throw VoltageEquationEvidenceError(c.image_message.empty() ? "Current clock image unavailable" : c.image_message, c.image_availability);
            last_.firmware_rail_clamps = inspect_vbios_rail_clamps(c.image, c.identity.device_id);
            const auto inspection = power_weights_->inspect_receipt();
            last_.power_weights = std::make_shared<PowerWeightsData>(power_weights_->state());
            if (!inspection.ok) throw std::runtime_error(inspection.message);
            const auto saved = last_.power_weights->receipt;
            if (prepare) {
                if (c.image != displayed_clock_image_)
                    throw std::runtime_error("The running clock image changed. Read it again and review the new settings.");
                if (saved ? (reviewed_owner.empty() || reviewed_owner != saved->id) : !reviewed_owner.empty())
                    throw std::runtime_error("The saved clock session changed. Read the clock table again.");
                auto receipt = saved ? revise_pascal_clock_receipt(c, *saved, *cmd.pascal_clock_edits)
                                     : make_pascal_clock_receipt(c, *cmd.pascal_clock_edits);
                if (saved) {
                    if (api_.replace_pascal_clock_receipt) api_.replace_pascal_clock_receipt(*saved, receipt);
                    else replace_pascal_clock_receipt({}, *saved, receipt);
                } else if (api_.power_weights.create_receipt) api_.power_weights.create_receipt(receipt);
                else create_weight_receipt({},receipt);
                auto shared = std::make_shared<PowerWeightsData>(*last_.power_weights);
                shared->receipt = std::make_shared<const PowerWeightReceipt>(std::move(receipt));
                shared->receipt_from_active_pointer = true;
                last_.power_weights = std::move(shared);
                result.message = "Clock settings reviewed and recovery record saved";
            } else {
                const bool active = saved && saved->is_pascal_clocks() && saved->phase == "active" &&
                    !saved->uncertain && !saved->restoring && saved->identity.architecture == c.identity.architecture;
                const bool original_image = active && saved->image == c.image;
                const bool edited_image = active && !original_image && derive_weight_receipt(*saved).clock_plan.image == c.image;
                std::optional<PascalClockTable> ranges;
                if (edited_image)
                    ranges = inspect_pascal_clocks(saved->image, c.identity.architecture);
                auto table = inspect_pascal_clocks(c.image, c.identity.architecture, ranges ? &*ranges : nullptr);
                if (!table.ok) throw VoltageEquationEvidenceError(table.message, VoltagePolicyAvailability::unsupported);
                if (table.device_id != c.identity.device_id)
                    throw std::runtime_error("The clock image belongs to another PCI device");
                if (timing_read) {
                    if(c.timing_sample)inspect_pascal_timings(table,c.image,c.identity.architecture,*c.timing_sample);
                    else table.timing_message=c.timing_sample_message.empty()?"A stable P0 controller sample is unavailable":c.timing_sample_message;
                }
                displayed_clock_image_ = std::move(c.image);
                last_.pascal_clocks = std::make_shared<const PascalClockTable>(std::move(table));
                last_.pascal_clock_fresh = true;
                result.message = "Read the running firmware clock table";
                if (original_image) last_.pascal_clock_original_receipt = saved->id;
                if (edited_image) last_.pascal_clock_active_receipt = saved->id;
            }
            last_.pascal_clock_availability = Availability::available;
            result.ok = true;
        } catch (const VoltageEquationEvidenceError& e) {
            last_.pascal_clock_fresh = false;
            last_.pascal_clock_availability = (e.kind == VoltagePolicyAvailability::unsupported || e.kind == VoltagePolicyAvailability::invalid)
                ? Availability::unsupported : Availability::transient;
            result.message = e.what();
        } catch (const std::exception& e) {
            last_.pascal_clock_fresh = false;
            result.message = e.what();
        }
        last_.pascal_clock_status = result.message;
        return result;
    }

    ActionResult execute_request(const Command& cmd) {
        ActionResult result{};
        if (!gpu_) { result.message = "No GPU selected"; return result; }
        const auto recovery_domain = clock_test_recovery_domain();
        if (cmd.operation == Command::Operation::restore_clock_test) {
            if (!recovery_domain || (cmd.advanced && (cmd.advanced->kind != AdvancedKind::clock_domain ||
                cmd.advanced->domain != *recovery_domain))) {
                result.message = "This clock offset has no pending test restoration."; return result;
            }
            return restore_clock_test();
        }
        if (recovery_domain) { result.message = "Restore the clock test before another operation."; return result; }
        if(cmd.operation==Command::Operation::save_full_profile)return save_full_profile(cmd);
        if((cmd.operation==Command::Operation::apply_catalog_profile||cmd.operation==Command::Operation::preflight_catalog_profile)&&cmd.catalog_profile&&annotation_only(*cmd.catalog_profile))
            return catalog_action(cmd);
        if(timing_cuda_&&timing_cuda_->pending()&&cmd.operation!=Command::Operation::timings_release_capture_hold){result.message="CUDA worker exit is unconfirmed; release capture resources before another operation";return result;}
        if (timings_ && timings_->pending() && cmd.operation!=Command::Operation::timings_release_capture_hold) { result.message="Timing helper exit is unconfirmed; further operations are blocked"; return result; }
        if(timing_owner_!=TimingOwner::none && cmd.operation!=Command::Operation::timings_release_capture_hold) {
            result.message="Release the retained temporary timing hold before another operation";return result;
        }
        if(cmd.operation==Command::Operation::preflight_catalog_profile)return catalog_action(cmd);
        // Controller requests must be restored before ordinary tuning, including
        // partial catalog transactions. Completed receipts remain comparison-only
        // until the entire group restores; they are never silently discarded.
        if(cmd.operation==Command::Operation::undo&&!undo_.empty()){
            const I2cProfileReceipt* receipt=undo_.back().catalog_i2c?&*undo_.back().catalog_i2c:nullptr;
            if(receipt){if(!i2c_session_){result.message="I2C session unavailable; catalog Undo retained";return result;}
                result=i2c_session_->restore_i2c_profile(*receipt);last_.i2c=i2c_session_->data();if(result.ok)undo_.pop_back();return result;}
            if(undo_.back().catalog_icx){if(!i2c_session_){result.message="iCX session unavailable; catalog Undo retained";return result;}
                result=i2c_session_->restore_icx_profile(*undo_.back().catalog_icx);last_.i2c=i2c_session_->data();if(result.ok)undo_.pop_back();return result;}
            auto& aggregate=undo_.back();
            for(const auto& completed:aggregate.completed)if((completed.catalog_i2c||completed.catalog_icx) && !verify_profile_undo(completed)){
                result.message="Completed controller restoration changed or is unreadable; grouped Undo retained before other writes";return result;
            }
            for(auto it=aggregate.group.begin();it!=aggregate.group.end();) {
                if(!it->catalog_i2c&&!it->catalog_icx){++it;continue;}
                if(!i2c_session_){result.message="I2C session unavailable; grouped Undo retained";return result;}
                const auto restored=it->catalog_icx?i2c_session_->restore_icx_profile(*it->catalog_icx):i2c_session_->restore_i2c_profile(*it->catalog_i2c);last_.i2c=i2c_session_->data();
                result.may_have_changed|=restored.may_have_changed;
                if(!restored.ok){result.message="Controller restoration must complete before other profile Undo: "+restored.message;return result;}
                aggregate.completed.push_back(std::move(*it));it=aggregate.group.erase(it);
            }
        }
        if (is_frequency_operation(cmd.operation)) return frequency_action(cmd);
        // These independent policy fields do not acquire or release a clock
        // request. Their own selected-field identity/readback gates apply.
        if (cmd.operation >= Command::Operation::power_integral_read && cmd.operation <= Command::Operation::power_integral_recover_profile)
            return power_integral_action(cmd);
        if (cmd.operation >= Command::Operation::voltage_policy_read && cmd.operation <= Command::Operation::voltage_policy_save)
            return voltage_policy_action(cmd);
        // These independently qualified requests own their own RM objects and
        // do not replace an I2C clamp, V/F hold, curve or clock-lock request.
        if(is_auxiliary_operation(cmd.operation))return cmd.operation<=Command::Operation::power_saving_save?power_saving_action(cmd):clock_gating_action(cmd);
        if (cmd.operation==Command::Operation::voltage_tables_read || cmd.operation==Command::Operation::voltage_tables_save)
            return voltage_tables_action(cmd);
        if (cmd.operation==Command::Operation::voltage_limits_read || cmd.operation==Command::Operation::voltage_limits_save)
            return voltage_limits_action(cmd);
        if (cmd.operation == Command::Operation::refresh_power_arbitration) {
            if (!arbitration_) { result.message = "Power arbitration unavailable"; return result; }
            last_.power_arbitration = std::make_shared<PowerArbitrationModel>(arbitration_->refresh());
            result.ok = last_.power_arbitration->freshness == ArbitrationFreshness::current;
            result.message = last_.power_arbitration->message;
            return result;
        }
        if (cmd.operation == Command::Operation::pascal_clock_read || cmd.operation == Command::Operation::pascal_clock_prepare || cmd.operation == Command::Operation::pascal_timing_read)
            return pascal_clock_action(cmd);
        if (cmd.operation == Command::Operation::gpu_task) {
            if (!cmd.task || !*cmd.task || !gpu_) { result.message = "Selected GPU unavailable."; return result; }
            try {
                result.message = (*cmd.task)(gpu_);
                result.ok = true;
            } catch (const std::exception& error) { result.message = error.what(); }
            return result;
        }
        if (cmd.operation == Command::Operation::read_tuning_support) {
            clear_tuning_inspection();
            dc_gpu_identity before{};
            if (!identity(before)) { result.message = "Selected GPU identity unavailable."; return result; }
            const auto fresh = read(true);
            if (!fresh.connected) { result.message = fresh.status; return result; }
            auto st = power_statics();
            bool unsupported = !power_bounds_api();
            const auto xoc = power_bounds_api() ? read_board_power_bounds(st, &unsupported, PowerRange::xoc) : std::nullopt;
            const auto power_note = xoc ? xoc_power_range_note(*xoc) :
                unsupported ? "XOC board request range unavailable." : "XOC board request range temporarily unreadable.";
            auto inventory = std::make_shared<VbiosOverrideInventory>();
            auto model_inputs = std::make_shared<ModelInputInventory>(read_model_inputs(api_.model_inputs, gpu_, before));
            try {
                PowerWeightCaptureApi api;
                api.evidence = api_.voltage_evidence;
                api.clock_bind = api_.clock_bind;
                const auto capture = capture_firmware_image(std::move(api), opened_, gpu_);
                if (capture.image_availability == VoltagePolicyAvailability::available)
                    *inventory = inspect_vbios_override_inventory(capture.image, capture.identity.device_id, capture.identity.architecture);
                else inventory->error = capture.image_message;
            } catch (const std::exception& error) {
                inventory->error = error.what();
            }
            dc_gpu_identity after{};
            if (!identity(after) || std::strcmp(after.driver,before.driver) || std::strcmp(after.vbios,before.vbios)) {
                invalidate_discovery();
                result.message = "The selected adapter or its driver changed during inspection. Read tuning support again.";
                return result;
            }
            last_.inspected_xoc_max_w = xoc ? std::optional<double>(xoc->high_mw / 1000.0) : std::nullopt;
            last_.inspected_xoc_note = power_note;
            result.ok = fresh.max_it_available || xoc.has_value() || model_inputs->error.empty() ||
                        (inventory->error.empty() && !inventory->families.empty());
            result.message = result.ok ? "Read tuning support for the selected GPU." : "No tuning capabilities could be confirmed.";
            last_.firmware_inventory = std::move(inventory);
            last_.model_inputs = std::move(model_inputs);
            return result;
        }
        if(cmd.operation==Command::Operation::firmware_feedback_preview||cmd.operation==Command::Operation::power_weights_read||cmd.operation==Command::Operation::power_weights_preview||cmd.operation==Command::Operation::power_weights_prepare||cmd.operation==Command::Operation::power_weights_inspect||cmd.operation==Command::Operation::maxwell_power_read||cmd.operation==Command::Operation::maxwell_power_preview){
            if(!power_weights_){result.message="Power relationship service unavailable";return result;}
            if(cmd.operation==Command::Operation::power_weights_read){const auto& data=power_weights_->read();result.ok=data.info_availability==VoltagePolicyAvailability::available;result.message=data.message;}
            else if(cmd.operation==Command::Operation::maxwell_power_read){const auto& data=power_weights_->read_maxwell_power();result.ok=data.maxwell_power||data.board_ceiling_available;result.message=data.message;}
            else if(cmd.operation==Command::Operation::firmware_feedback_preview && cmd.firmware_feedback_edit){const auto preview=power_weights_->preview_firmware_feedback(*cmd.firmware_feedback_edit);result.ok=preview.ok;result.message=preview.message;}
            else if(cmd.operation==Command::Operation::maxwell_power_preview&&cmd.maxwell_power_edit){const auto preview=power_weights_->preview_maxwell_power(*cmd.maxwell_power_edit);result.ok=preview.ok;result.message=preview.message;}
            else if(cmd.operation==Command::Operation::power_weights_inspect){const auto inspected=power_weights_->inspect_receipt(cmd.power_weight_receipt_id);result.ok=inspected.ok;result.message=inspected.message;}
            else if(cmd.operation==Command::Operation::power_weights_prepare){if(!cmd.enabled)result.message="Unlock controls before activation";else{const auto prepared=power_weights_->prepare_activation(cmd.firmware_feedback_edit.get(),cmd.feedback_preview_sha256);result.ok=prepared.ok;result.message=prepared.message;}}
            else if(cmd.power_weight_requests){const auto preview=power_weights_->preview(*cmd.power_weight_requests);result.ok=preview.ok;result.message=preview.message;}
            else result.message="Select relationship weights to preview";
            last_.power_weights=std::make_shared<PowerWeightsData>(power_weights_->state());return result;
        }
        if (cmd.operation == Command::Operation::refresh_perf_diagnostics) {
            if (!perf_) { result.message = "PERF diagnostics unavailable"; return result; }
            last_.perf_diagnostics = std::make_shared<PerfViewModel>(perf_->refresh());
            result.ok = std::all_of(last_.perf_diagnostics->groups.begin(), last_.perf_diagnostics->groups.end(),
                [](const auto& group) { return group.freshness == PerfFreshness::current; });
            result.message = result.ok ? "PERF diagnostics refreshed" : "PERF diagnostics refreshed; inspect individual group status";
            return result;
        }
        if (is_i2c_operation(cmd.operation)) {
            if (!i2c_session_) { result.message="I2C session unavailable"; return result; }
            // I2C validates the selected controller and owns its own temporary
            // hold. It must never release an unrelated/user-owned V/F request.
            result=i2c_session_->execute(cmd); last_.i2c=i2c_session_->data(); return result;
        }
        if (cmd.operation == Command::Operation::set_rail_mode) {
            dc_gpu_identity id{}; if (!identity(id)) { result.message = "GPU identity unavailable; rail mode unchanged"; return result; }
            rail_mode_ = cmd.enabled; last_.rail_mode_known = true; last_.rail_mode_enabled = rail_mode_; result.ok = true; result.message = rail_mode_ ? "Rail limits session mode enabled" : "Rail limits session mode disabled"; return result;
        }
        if (cmd.operation == Command::Operation::set_xoc) {
            dc_gpu_identity id{}; if (!identity(id) || !api_.clkdom_flags_set || !api_.clkdom_flags) { result.message = "XOC session gate unavailable"; return result; }
            if (api_.clkdom_flags_set(gpu_, cmd.enabled ? 1 : 0, cmd.enabled ? 1 : 0) != DC_OK) { result.message = "XOC session gate update failed"; return result; }
            bool actual = false; if (!current_xoc(actual) || actual != cmd.enabled) { last_.xoc_known = false; result.message = "XOC session gate readback unavailable or mismatched"; return result; }
            last_.xoc_known = true; last_.xoc_enabled = actual; result.ok = true; result.message = actual ? "XOC session mode enabled" : "XOC session mode disabled"; return result;
        }
        if (cmd.operation==Command::Operation::release_hold) {
            // The released hold's own entry goes with it. A failed release or a remaining
            // recovery keeps the hold owned, and so its entry as the retry.
            auto r=release_hold(); if (r.ok) drop_released_hold_entries();
            return r;
        }
        if (cmd.operation==Command::Operation::restore_raised_limits) return restore_raised_limits();
        if (cmd.operation==Command::Operation::keep_raised_limits && tuning_) {
            const auto r=tuning_->keep_raised(); last_.tuning=tuning_->state();
            ActionResult out; out.ok=r.ok; out.message=r.message; return out;
        }
        if (cmd.operation == Command::Operation::prepare_scoped_profile || cmd.operation == Command::Operation::save_scoped_profile) return scoped_action(cmd);
        if(cmd.operation==Command::Operation::save_fan_profile)return fan_profile_action(nullptr,cmd.profile_path);
        if (cmd.operation == Command::Operation::save_curve_profile) {
            if (cmd.profile_path.empty() && !cmd.return_captured_profile) { result.message = "Choose a V/F profile path"; return result; }
            try {
                // Explicit save captures fresh configured requests, never the UI draft.
                const auto captured = read(true);
                deliver_capture(cmd, capture_curve_profile(captured), result);
                result.message = cmd.return_captured_profile ? "Configured V/F curve captured"
                    : "Configured V/F curve saved. Loading stages a draft; Apply remains explicit.";
            } catch (const std::exception& error) { result.message = std::string("V/F profile save failed: ") + error.what(); }
            return result;
        }
        // A release before a refusal or a fresh result still reports that it may have changed requests.
        const auto carry=[&result](ActionResult r){ r.may_have_changed|=result.may_have_changed; return r; };
        // Max it releases this window's lock itself, after its own checks that write nothing.
        if ((cmd.operation==Command::Operation::reset_controls || cmd.operation==Command::Operation::hold_curve_point)
            && frequency_ && frequency_->needs_cleanup()) {
            result=release_frequency(); if (!result.ok) return result;
            result.ok=false;
        }
        if (cmd.operation==Command::Operation::reset_controls) return carry(reset_action());
        if (i2c_session_ && i2c_session_->holds_clock()) {
            // Fan, power and memory requests leave the clamped clock alone.
            const bool tuning=cmd.operation==Command::Operation::apply || cmd.operation==Command::Operation::stock || cmd.operation==Command::Operation::undo;
            if(!(tuning && hold_compatible(cmd)) && cmd.operation!=Command::Operation::timings_read && cmd.operation!=Command::Operation::save_profile){
                result.message="Release the owned I2C request and clock clamp before other tuning writes";return result;}
        } else if (catalog_grouping_ && catalog_i2c_plan_ && i2c_session_ && i2c_session_->owned()) {
            // A profile's later parts follow its own controller request only while that still reads back.
            const auto verified=i2c_session_->verify_i2c_profile(*catalog_i2c_plan_);last_.i2c=i2c_session_->data();
            if(!verified.ok){result.message="Controller request changed before dependent tuning: "+verified.message;return result;}
        }
        if (cmd.operation == Command::Operation::verify_clock_offset) return verify_clock_offset(cmd);
        if (cmd.operation == Command::Operation::verify_all_clock_offsets) return verify_all_clock_offsets();
        if (cmd.operation==Command::Operation::max_it) return carry(max_action(cmd));
        if (cmd.operation==Command::Operation::hold_curve_point) {
            const auto serial=hold_request_serial_; const auto r=hold_action(cmd);
            // hold_action also runs inside Max it's group, so only this direct request records the hold.
            if (hold_request_serial_!=serial && r.may_have_changed && tuning_ && tuning_->state().owned) {
                auto held=std::make_unique<Undo>(); held->control=ControlId::count; held->max_hold_only=hold_request_serial_; held->manual_hold=true; remember(*held);
            }
            return carry(r);
        }
        if (cmd.operation==Command::Operation::undo && !undo_.empty() && undo_.back().max_hold_only) {
            // A new manual hold may even use the same voltage as a released Max it hold.
            if (undo_.back().max_hold_only==hold_request_serial_ && maintenance_needed()) result=release_hold();
            else { result.ok=true; result.message=undo_.back().manual_hold ? "V/F hold already released" : "Max it V/F hold already released"; }
            if (result.ok) undo_.pop_back();
            return result;
        }
        // Board power, policies, fan and memory keep the hold; other Undo entries release it first.
        if (cmd.operation==Command::Operation::undo && hold_owned() && (undo_.empty() || !hold_compatible_undo(undo_.back()))) {
            result=carry(release_hold()); if (!result.ok) return result;
            result.ok=false; result.message.clear();
        }
        if (hold_owned() && cmd.operation!=Command::Operation::save_profile && !is_timing_operation(cmd.operation) && !hold_compatible(cmd)) {
            result.ok=false; result.message="Release the owned V/F hold first; this write can move the held point or its voltage headroom"; return result;
        }
        if (is_timing_operation(cmd.operation)) return timing_action(cmd);
        if (cmd.operation>=Command::Operation::voltage_tables_read && cmd.operation<=Command::Operation::voltage_tables_save)
            return voltage_tables_action(cmd);
        if (cmd.operation>=Command::Operation::voltage_limits_read && cmd.operation<=Command::Operation::voltage_limits_save)
            return voltage_limits_action(cmd);
        if(cmd.operation==Command::Operation::apply_catalog_profile)return catalog_action(cmd);
        if (cmd.operation == Command::Operation::save_profile || cmd.operation == Command::Operation::load_profile) return profile_action(cmd);
        if (cmd.operation == Command::Operation::apply_scoped_profile) return scoped_action(cmd);
        if (cmd.operation == Command::Operation::apply_curve || cmd.operation == Command::Operation::reset_curve) return curve_action(cmd, false);
        if (cmd.operation == Command::Operation::undo && !undo_.empty() && undo_.back().curve_entry) return carry(curve_action(cmd, true));
        if (cmd.operation == Command::Operation::undo && !undo_.empty() && undo_.back().rail_entry) return carry(rail_action(cmd, true));
        if (cmd.rail && (cmd.operation == Command::Operation::apply || cmd.operation == Command::Operation::stock)) return rail_action(cmd, false);
        if (cmd.operation == Command::Operation::undo && !undo_.empty() && undo_.back().advanced_entry) return carry(advanced_action(cmd, true));
        if(cmd.operation==Command::Operation::undo&&!undo_.empty()&&undo_.back().catalog_power_saving){
            if(!power_saving_){result.message="Power saving service unavailable; catalog Undo retained";return result;}
            const auto restored=power_saving_->restore(*undo_.back().catalog_power_saving);result.ok=restored.ok;result.may_have_changed|=restored.may_have_changed;result.message=restored.message;
            if(result.ok)undo_.pop_back();last_.power_saving=std::make_shared<PowerSavingData>(power_saving_->state());return result;
        }
        if(cmd.operation==Command::Operation::undo&&!undo_.empty()&&undo_.back().catalog_clock_gating){
            if(!clock_gating_){result.message="Clock gating service unavailable; catalog Undo retained";return result;}
            const auto restored=clock_gating_->restore(*undo_.back().catalog_clock_gating);result.ok=restored.ok;result.may_have_changed|=restored.may_have_changed;result.message=restored.message;
            if(result.ok)undo_.pop_back();last_.clock_gating=std::make_shared<ClockGatingData>(clock_gating_->state());return result;
        }
        if(cmd.operation==Command::Operation::undo&&!undo_.empty()&&undo_.back().catalog_voltage_tables){
            if(!voltage_tables_){result.message="Voltage request service unavailable; catalog Undo retained";return result;}
            const auto restored=voltage_tables_->restore(*undo_.back().catalog_voltage_tables);result.ok=restored.ok;result.may_have_changed|=restored.may_have_changed;result.message=restored.message;
            if(result.ok)undo_.pop_back();last_.voltage_tables=std::make_shared<VoltageTablesData>(voltage_tables_->state());return result;
        }
        if(cmd.operation==Command::Operation::undo&&!undo_.empty()&&undo_.back().catalog_voltage_limits){
            if(!voltage_limits_){result.message="Voltage definitions/device delay service unavailable; catalog Undo retained";return result;}
            const auto restored=voltage_limits_->restore(*undo_.back().catalog_voltage_limits);result.ok=restored.ok;result.may_have_changed|=restored.may_have_changed;result.message=restored.message;
            if(result.ok)undo_.pop_back();last_.voltage_limits=std::make_shared<VoltageLimitsData>(voltage_limits_->state());return result;
        }
        if(cmd.operation==Command::Operation::undo&&!undo_.empty()&&undo_.back().catalog_integral){
            if(!power_integral_){result.message="Power feedback service unavailable; catalog Undo retained";return result;}
            const auto restored=power_integral_->restore(*undo_.back().catalog_integral);result.ok=restored.ok;result.may_have_changed|=restored.may_have_changed;result.message=restored.message;
            if(result.ok)undo_.pop_back();last_.power_integral=std::make_shared<PowerIntegralData>(power_integral_->data());return result;
        }
        if(cmd.operation==Command::Operation::undo&&!undo_.empty()&&undo_.back().catalog_voltage_policy){
            if(!voltage_policy_){result.message="Voltage-policy service unavailable; catalog Undo retained";return result;}
            const auto restored=voltage_policy_->restore(*undo_.back().catalog_voltage_policy);result.ok=restored.ok;result.may_have_changed|=restored.may_have_changed;result.message=restored.message;
            if(result.ok)undo_.pop_back();last_.voltage_policies=std::make_shared<VoltagePolicyData>(voltage_policy_->state());return result;
        }
        if(cmd.operation==Command::Operation::undo&&!undo_.empty()&&undo_.back().catalog_timing){
            if(!timings_){result.message="Timing helper unavailable; catalog Undo retained";return result;}
            const auto restored=timings_->restore(*undo_.back().catalog_timing);note_timing_edit(restored.undo);result.ok=restored.ok;result.may_have_changed|=restored.may_have_changed;result.message=restored.message;
            if(result.ok)undo_.pop_back();timing_data_.snapshot=timings_->capture();++timing_data_.capture_revision;timing_data_.message=result.message;timing_data_.message_ok=result.ok;
            timing_data_.message_source=TimingViewData::Source::other;timing_data_.capture_note.clear();last_.timings=std::make_shared<TimingViewData>(timing_data_);return result;
        }
        if (cmd.advanced && (cmd.operation == Command::Operation::apply || cmd.operation == Command::Operation::stock)) return advanced_action(cmd, false);
        if (cmd.power_policy && (cmd.operation == Command::Operation::apply || cmd.operation == Command::Operation::stock)) return execute_policy(cmd);
        if (cmd.operation == Command::Operation::undo && !undo_.empty() && undo_.back().control == ControlId::count) {
            // Retain typed comparison receipts for completed fields until the
            // whole original selection is verified. Later restores may affect
            // them; only mismatched/unreadable receipts return to pending work.
            const auto parent=undo_.size()-1;
            const auto recheck_completed=[&]{auto& aggregate=undo_[parent];for(auto it=aggregate.completed.begin();it!=aggregate.completed.end();){bool matches=false;try{matches=verify_profile_undo(*it);}catch(...){matches=false;}
                    if(!matches){aggregate.group.push_back(std::move(*it));it=aggregate.completed.erase(it);}else ++it;}};
            // A power step's note that a driver-derived current was not restored is kept for the result.
            std::string derived_notes;
            while (!undo_.back().group.empty()) {
                auto& group = undo_.back().group;
                // Restore admission before dependent writes when it was
                // disabled last, and after them when it was enabled first.
                const bool timing_memory=undo_.back().timing_memory_group;
                auto it = std::min_element(group.begin(),group.end(),[&](const Undo& a,const Undo& b){const auto rank=[&](const Undo& item){
                    if(item.catalog_i2c||item.catalog_icx)return -100;
                    if(item.catalog_voltage_policy)return item.catalog_voltage_policy->restoration_order()*10;
                    if(timing_memory){if(memory_receipt(item))return 0;if(timing_receipt(item))return 10;return item.control==ControlId::core?6:5;}
                    return item.control==ControlId::core?10:0;};return rank(a)<rank(b);});
                const size_t position = it == group.end() ? 0 : static_cast<size_t>(it - group.begin());
                auto item = std::make_unique<Undo>(group[position]);const auto parent_index=undo_.size()-1,temporary_index=undo_.size();undo_.push_back(std::move(*item)); Command single{}; single.operation = Command::Operation::undo;
                ActionResult step;
                const auto retain_temporary_state=[&]{
                    if(undo_.size()>temporary_index){ // nested child may have advanced its own recovery receipts
                        undo_[parent_index].group[position]=std::move(undo_[temporary_index]);undo_.resize(temporary_index);
                    }else if(undo_.size()==temporary_index){ // verified child consumed itself before a later failure
                        auto& aggregate=undo_[parent_index];aggregate.completed.push_back(std::move(aggregate.group[position]));aggregate.group.erase(aggregate.group.begin()+position);
                    }
                };
                const auto exception_result=[&](const std::string& reason){
                    retain_temporary_state();
                    recheck_completed();
                    bool retained=undo_.size()>parent_index&&!undo_[parent_index].group.empty();
                    if(!retained&&undo_.size()>parent_index)undo_.erase(undo_.begin()+parent_index);
                    result.may_have_changed=true;result.message="Profile Undo refresh/operation failed: "+reason+(retained?"; remaining aggregate Undo retained":"; completed components removed from Undo");return result;
                };
                try { step = execute(single); } catch (const std::exception& e) { return exception_result(e.what()); } catch (...) { return exception_result("unknown failure"); }
                result.may_have_changed = result.may_have_changed || step.may_have_changed;
                if (!step.ok) { retain_temporary_state();recheck_completed();result.message = "Profile Undo incomplete: " + step.message + "; aggregate Undo and completed-field receipts retained"; return result; }
                if (const auto note = step.message.find(" not restored: "); note != std::string::npos) { const auto start = step.message.rfind("; ", note); if (start != std::string::npos) derived_notes += step.message.substr(start); }
                auto& aggregate=undo_.back();aggregate.completed.push_back(std::move(aggregate.group[position]));aggregate.group.erase(aggregate.group.begin()+position);
            }
            recheck_completed();if(!undo_.back().group.empty()){result.message="Profile Undo final selected readback differs or is unavailable; typed recovery and completed-field receipts retained";return result;}
            undo_.pop_back(); result.ok = true; result.message = "Profile requests restored" + derived_notes; return result;
        }
        // execute recurses for grouped profile Undo. Keep large typed
        // snapshots on the heap rather than multiplying per-call stack use.
        const bool undoing = cmd.operation == Command::Operation::undo;
        if (undoing && undo_.empty()) { result.message = result.may_have_changed ? "Owned V/F hold released; nothing else to undo" : "Nothing to undo"; return result; }
        const ControlId control = undoing ? undo_.back().control : cmd.control;
        dc_gpu_identity id{}; if (!identity(id)) { result.message = "GPU identity read failed or changed; no write issued"; return result; }
        if (control == ControlId::power) {
            result=carry(execute_power(cmd,undoing));
            // Explicit power operations refresh their coupled policies even without
            // ordinary telemetry polling (including paused/minimized sessions).
            if (result.may_have_changed || result.ok) read(true);
            return result;
        }
        if (control == ControlId::fan) {
            if ((undoing && !api_.fan_restore) || (!undoing && !(cmd.operation == Command::Operation::stock ? api_.fan_reset != nullptr : (api_.fan_set && api_.fan_restore)))) { result.message = "Fan control interface unavailable"; return result; }
            auto prior_storage=std::make_unique<Undo>();auto& prior=*prior_storage; prior.control = control; const bool captured = capture_fan(prior.fan);
            const bool auto_request = !undoing && cmd.operation == Command::Operation::stock;
            if (!captured && !auto_request && !undoing) { result.message = "Fan requests could not be captured; no write issued"; return result; }
            if (!undoing && !auto_request && (!std::isfinite(cmd.value) || std::trunc(cmd.value) != cmd.value || cmd.value < 0 || cmd.value > 100)) { result.message = "Fan request must be a whole percentage from 0 to 100"; return result; }
            if(!undoing&&captured){bool same=prior.fan.count>0;for(uint32_t i=0;i<prior.fan.count;++i){const auto& f=prior.fan.fans[i];same=same&&(auto_request?!f.manual:(f.manual&&f.level_valid&&f.level==static_cast<int32_t>(cmd.value)));}if(same){result.ok=true;result.message="Requested fan policies already match";return result;}}
            if(!undoing)before_history("fan",[this]{return history_fan();},!auto_request);
            if (!undoing && captured && api_.fan_restore) remember(prior);
            dc_outcome out{}; dc_status status;
            std::optional<dc_fan_snapshot> rebased_fan_undo;bool fan_undo_noop=false;
            if(undoing && undo_.back().fan_after){
                dc_fan_state live{};live.size=sizeof(live);const auto& original=undo_.back().fan;const auto& requested=*undo_.back().fan_after;
                if(retry(api_.fan_state,gpu_,&live)!=DC_OK||!identity(id)||live.count!=original.count||!std::memchr(live.source,0,sizeof(live.source))){result.message="Fan Undo binding unavailable or changed";return result;}
                dc_fan_snapshot before_edit=original,after_edit=requested;
                try{FanProfile original_profile;original_profile.slot=id.slot;original_profile.uuid=id.uuid;original_profile.requests=original;
                    rebased_fan_undo=stage_fan_profile(original_profile,id,live);
                    // Fan IDs and policy numbers belong to one interface: compare in the one that answers now.
                    if(std::strcmp(live.source,original.source)){before_edit=*rebased_fan_undo;original_profile.requests=requested;after_edit=stage_fan_profile(original_profile,id,live);}
                }catch(const std::exception& e){result.message=std::string("Fan Undo binding unavailable: ")+e.what();return result;}
                for(uint32_t i=0;i<live.count;++i){const auto& f=live.fans[i];auto matches=[&](const dc_fan_snapshot& state){for(uint32_t j=0;j<state.count;++j){const auto& r=state.fans[j];if(r.id==f.id&&r.manual==f.manual&&r.policy==f.policy&&(!r.manual||r.level==int32_t(f.level)))return true;}return false;};
                    if(!matches(before_edit)&&!matches(after_edit)){result.message="Fan Undo conflicts with an external request";return result;}}
                fan_undo_noop=fan_profile_matches(*rebased_fan_undo,live);
            }
            if(undoing&&rebased_fan_undo&&fan_undo_noop){status=DC_OK;out.ok=1;}
            else if (undoing) status = api_.fan_restore(gpu_, rebased_fan_undo?&*rebased_fan_undo:&undo_.back().fan, &out);
            else if (auto_request) status = api_.fan_reset(gpu_, &out);
            else status = api_.fan_set(gpu_, static_cast<int32_t>(cmd.value), &out);
            result.may_have_changed |= !(undoing&&rebased_fan_undo&&fan_undo_noop); result.ok = status == DC_OK && out.ok;
            // The write this entry belongs to can have been refused as well. The fans still as saved are undone.
            if (undoing && !rebased_fan_undo && !result.ok && captured && same_fans(prior.fan, undo_.back().fan)) {
                dc_fan_snapshot now{}; dc_gpu_identity now_id{};
                result.ok = capture_fan(now) && identity(now_id) && same_fans(now, undo_.back().fan);
                if (result.ok) { out.ok = 1; std::snprintf(out.message, sizeof(out.message), "Fan requests already match the saved ones"); }
            }
            if(undoing&&rebased_fan_undo&&result.ok){
                dc_gpu_identity verified_id{};dc_fan_state after{};after.size=sizeof(after);
                if(!identity(verified_id)||retry(api_.fan_state,gpu_,&after)!=DC_OK||!identity(verified_id)||!fan_profile_matches(*rebased_fan_undo,after)){
                    result.ok=false;result.message="Fan Undo identity or requested-state readback differs; Undo retained";
                }
            }
            if (!undoing && result.ok) {
                bool verified = false;
                // Drivers can acknowledge a write before the requested duty is visible.
                for (int attempt = 0; attempt <= 20; ++attempt) {
                    dc_fan_snapshot after{};
                    dc_gpu_identity verified_id{};
                    if (!identity(verified_id) || !capture_fan(after) || !identity(verified_id)) break;
                    if (captured) {
                        if (std::strcmp(after.source, prior.fan.source) || after.count != prior.fan.count) break;
                        const auto has_id = [&](const auto& fan) {
                            return std::any_of(after.fans, after.fans + after.count,
                                               [&](const auto& row) { return row.id == fan.id; });
                        };
                        if (!std::all_of(prior.fan.fans, prior.fan.fans + prior.fan.count, has_id)) break;
                    }
                    verified = std::all_of(after.fans, after.fans + after.count, [&](const auto& fan) {
                        return auto_request ? !fan.manual : fan.manual && fan.level == static_cast<int32_t>(cmd.value);
                    });
                    if (verified || !captured || attempt == 20) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                if (!verified) { result.ok = false; result.message = "Fan readback differs or is unavailable; Undo retained when captured"; }
            }
            if (result.message.empty()) result.message = out.message[0] ? out.message : (result.ok ? "Fan request applied" : "Fan request failed");
            if ((!captured || !api_.fan_restore) && auto_request) result.message += "; prior fan requests were unreadable and cannot be undone";
            if (undoing && result.ok) undo_.pop_back();
            return result;
        }
        if (control == ControlId::boost) {
            if (!api_.boost || !api_.boost_set) { result.message = "Voltage boost interface unavailable"; return result; }
            int32_t before = 0;
            if (retry(api_.boost, gpu_, &before) != DC_OK || before < 0 || before > 100) { result.message = "Voltage boost request unreadable; no write issued"; return result; }
            double target = undoing ? undo_.back().value : (cmd.operation == Command::Operation::stock ? 0 : cmd.value);
            if (!std::isfinite(target) || std::trunc(target) != target || target < 0 || target > 100) { result.message = "Voltage boost must be a whole percentage from 0 to 100"; return result; }
            result.requested = target; if (target == before) { result.ok = true; result.readback = before; result.message = "Voltage boost already matches"; if (undoing) undo_.pop_back(); return result; }
            if(!undoing)before_history("boost",[this]{return history_daily({ControlId::boost});});
            if (!undoing) { auto prior_storage=std::make_unique<Undo>();auto& prior=*prior_storage; prior.control = control; prior.value = before; remember(prior); }
            dc_outcome out{}; const dc_status status = api_.boost_set(gpu_, static_cast<int64_t>(target), &out); result.may_have_changed = true;
            int32_t after = 0; dc_gpu_identity check{};
            if (!identity(check) || retry(api_.boost, gpu_, &after) != DC_OK) { result.message = "Voltage boost readback unavailable; Undo retained"; return result; }
            result.readback = after; result.ok = status == DC_OK && out.ok && after == target;
            result.message = out.message[0] ? out.message : (result.ok ? "Voltage boost applied" : "Voltage boost write failed");
            if (after != target) result.message += "; readback differs from request";
            if (undoing && result.ok) undo_.pop_back(); return result;
        }
        const bool memory = control == ControlId::memory;
        const bool legacy_core = !memory && pre_pascal_architecture();
        if ((!memory && control != ControlId::core) || !api_.range || !api_.set_offset ||
            (memory && (!api_.scale || !api_.step)) ||
            (!memory && (!api_.clock_step || (!legacy_core && (!api_.snapshot || !api_.apply_deltas))))) {
            result.message = "Offset interface unavailable"; return result;
        }
        dc_offset_range before{}; dc_mem_offset_scale scale{}; scale.scale = 1;
        const uint32_t type = memory ? 2u : 0u;
        if (retry(api_.range, gpu_, type, &before) != DC_OK || !before.present || (memory && (retry(api_.scale, gpu_, &scale) != DC_OK || !scale.scale))) { result.message = "Offset readback or scale unavailable; no write issued"; return result; }
        if(!undoing&&memory&&catalog_memory_guard_&&cmd.expected_request_raw&&before.current!=*cmd.expected_request_raw){result.message="Memory request changed before catalog dispatch; no write issued";return result;}
        uint32_t step = 1, core_step = 0; int32_t measured = 0;
        if (memory) step = api_.step(gpu_); else if (retry(api_.clock_step, gpu_, &core_step, &measured) != DC_OK || !core_step) step = 0;
        if (!step) { result.message = "Offset step unavailable; no write issued"; return result; }
        auto prior_storage=std::make_unique<Undo>();auto& prior=*prior_storage; prior.control = control; prior.value = before.current; prior.scale = scale.scale;
        if (undoing && memory && undo_.back().scale != scale.scale) { result.message = "Memory offset scale changed; Undo retained with no write issued"; return result; }
        if(undoing&&memory&&undo_.back().attempted_memory&&before.current!=undo_.back().value&&before.current!=*undo_.back().attempted_memory){result.message="Selected memory request changed outside the catalog attempt; Undo retained";return result;}
        if (!memory) {
            const bool saved_curve = undoing && undo_.back().core_curve_captured;
            if (legacy_core && saved_curve) {
                result.message = "Core Undo architecture changed; captured V/F state was preserved";
                return result;
            }
            if (!legacy_core && undoing && !saved_curve) {
                result.message = "Core offset-only Undo requires the same legacy architecture; no write issued";
                return result;
            }
            if (!legacy_core) {
                std::string why;
                prior.core_curve_captured = curve_table(prior.curve, prior.curve_points, why, &prior.curve_layout);
                if (!prior.core_curve_captured) {
                    result.message = "Complete V/F curve snapshot unavailable; no write issued"; return result;
                }
                if (saved_curve && (!same_curve_geometry(prior.curve, undo_.back().curve) ||
                    !same_curve_layout(prior.curve_layout, undo_.back().curve_layout) ||
                    !same_curve_mapping(undo_.back().curve_points, prior.curve_points, prior.curve.freq_div))) {
                    result.message = "V/F geometry changed; core Undo retained with no write issued"; return result;
                }
            }
        }
        double target = undoing ? static_cast<double>(undo_.back().value) / scale.scale : (cmd.operation == Command::Operation::stock ? 0.0 : cmd.value);
        // Another tool can leave a request between two steps; Undo then goes to the step below it.
        if (undoing && memory) target = static_cast<double>(undo_.back().value / static_cast<int32_t>(step) * static_cast<int32_t>(step)) / scale.scale;
        double scaled = target * scale.scale;
        if (!std::isfinite(scaled) || scaled < std::numeric_limits<int32_t>::min() || scaled > std::numeric_limits<int32_t>::max() || std::trunc(scaled) != scaled) { result.message = "Offset is not exactly representable; no write issued"; return result; }
        if (!memory) scaled = static_cast<double>(core_bin(target, core_step, before.low));
        if (scaled < before.low || scaled > before.high || (memory && static_cast<int64_t>(scaled) % step)) { result.message = "Offset is outside the current range or step; no write issued"; return result; }
        const int32_t units = static_cast<int32_t>(scaled); result.requested = target;
        if(memory&&catalog_memory_guard_)prior.attempted_memory=units;
        if (units == before.current && (!undoing || memory)) { result.ok = true; result.readback = scaled / scale.scale; result.message = "Offset already matches"; if (!memory && units != target) result.message += "; request was snapped down to the card's clock grid"; if (undoing) undo_.pop_back(); return result; }
        if(!undoing){if(memory)before_history("memory",[this]{return history_daily({ControlId::memory});});else before_full_history("core-offset");}
        if (!undoing) remember(prior);
        dc_outcome out{}; dc_status status = DC_OK;
        if (units != before.current) { status = api_.set_offset(gpu_, type, memory ? target : scaled, memory || !legacy_core, &out); result.may_have_changed = true; }
        dc_offset_range after{}; dc_gpu_identity check{};
        if (!identity(check) || retry(api_.range, gpu_, type, &after) != DC_OK || !after.present) { result.message = "Offset readback unavailable; Undo retained"; return result; }
        result.readback = static_cast<double>(after.current) / scale.scale;
        result.ok = status == DC_OK && (units == before.current || out.ok) && after.current == units;
        result.message = out.message[0] ? out.message : (result.ok ? "Offset applied" : "Offset write failed");
        if (after.current != units) result.message += "; readback differs from requested value";
        if (undoing && units != undo_.back().value) result.message += "; the earlier request was between two steps";
        if (!undoing && !memory && units != target) result.message += "; request was snapped down to the card's clock grid";
        if (legacy_core) result.message += "; only the core offset was verified";
        if (undoing && !memory && result.ok && undo_.back().core_curve_captured) {
            const auto& saved = undo_.back().curve; dc_outcome curve_out{};
            const auto curve_status = api_.apply_deltas(gpu_, saved.deltas, saved.count, &curve_out); result.may_have_changed = true;
            dc_vf_delta_snapshot got{}; dc_vf_layout got_layout{}; std::vector<dc_vf_point> got_points; std::string why;
            result.ok = curve_status == DC_OK && curve_out.ok && identity(check) && curve_table(got, got_points, why, &got_layout) && same_curve(saved, got) && same_curve_layout(undo_.back().curve_layout, got_layout) && same_curve_mapping(undo_.back().curve_points, got_points, saved.freq_div);
            if (!result.ok) result.message += "; V/F delta restoration was incomplete or unreadable; Undo retained";
        }
        if (undoing && result.ok) undo_.pop_back(); return result;
    }
};
}
namespace {
// The application always has disk Undo. A test that brings no storage gets one that keeps nothing.
CoreApi with_history(CoreApi api) {
    if (!api.history) {
        api.history = std::make_shared<ProfileHistorySink>();
        api.history->save = [](const std::string&, const ProfileJson&) {};
        api.history->backup = [](const ProfileJson&) { return std::string("test backup"); };
    }
    return api;
}
}
std::unique_ptr<IBackend> create_core_backend_for_test(CoreApi api) { return std::make_unique<Client>(with_history(std::move(api))); }
std::unique_ptr<IBackend> create_core_backend_for_test(CoreApi api,std::unique_ptr<TimingCudaProcess> workload) { return std::make_unique<Client>(with_history(std::move(api)),std::move(workload)); }
std::unique_ptr<IBackend> create_core_backend(std::shared_ptr<HeadroomMarkers> markers) {
    auto api = core_api();
    api.tuning.markers = std::move(markers);
    return std::make_unique<Client>(std::move(api));
}
PowerWeightCapture capture_power_weights_from_core(const std::string& slot,const std::string& uuid,bool registry,bool clock_only,bool timing,bool board_ceiling,bool feedback){
#ifdef _WIN32
    if(slot.empty()||uuid.empty())throw VoltageEquationEvidenceError("Weight capture target is incomplete",VoltagePolicyAvailability::invalid);
    Client client(core_api());std::string why;VoltagePolicyAvailability failure{};
    if(!client.open_target(slot,why,failure))throw VoltageEquationEvidenceError("Cannot open weight capture target: "+why,failure);
    auto capture=feedback?client.capture_feedback_state(registry):board_ceiling?client.capture_board_firmware(registry):client.capture_weight_state(registry,clock_only,timing);
    if(board_ceiling)capture.board_ceiling=client.read_board_ceiling();
    if(std::string(capture.adapter.slot)!=slot||std::string(capture.adapter.uuid)!=uuid)throw std::runtime_error("Weight capture adapter differs from selected target");
    const auto closed=client.prepare_close();if(!closed.ok||closed.may_have_changed)throw std::runtime_error("Read-only weight capture did not close cleanly");client.close();return capture;
#else
    (void)slot;(void)uuid;(void)registry;(void)clock_only;(void)timing;throw std::runtime_error("Weight host requires Windows");
#endif
}
}
