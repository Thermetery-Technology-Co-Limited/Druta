// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// Explicit read and read-only preview; never applies or refreshes a driver.
#include "core_client.h"
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cwchar>
#include <optional>
using namespace druta::ui;
namespace {
std::string ascii(const wchar_t* value){std::string out;for(;*value;++value){if(*value<0||*value>127)return {};out.push_back(static_cast<char>(*value));}return out;}
bool matches(const LiveData& data,const std::string& slot,const std::string& uuid){return data.connected&&data.identity.nvapi_ok&&data.identity.nvapi_selected&&!data.identity.pairing_error[0]&&data.identity.slot==slot&&data.identity.uuid==uuid;}

int read_ceiling_editor(IBackend& backend, const std::string& slot, const std::string& uuid,
                        std::optional<uint32_t> requested_mw) {
    ProfileJson report = {{"slot", slot}, {"uuid", uuid}, {"control", "board_power_maximum"},
                          {"hardware_write_requested", false}, {"ok", false}};
    try {
        const auto before = backend.read(true);
        if (!matches(before, slot, uuid)) throw std::runtime_error("Selected adapter identity mismatch");
        report["driver"] = before.identity.driver;
        report["vbios"] = before.identity.vbios;
        if (before.clock_architecture) report["architecture"] = *before.clock_architecture;

        Command command;
        command.operation = Command::Operation::maxwell_power_read;
        const auto result = backend.execute(command);
        report["editor_read"] = {{"ok", result.ok}, {"message", result.message},
                                 {"may_have_changed", result.may_have_changed}};
        const auto after = backend.read(false);
        if (!matches(after, slot, uuid) || std::string(before.identity.driver) != after.identity.driver ||
            std::string(before.identity.vbios) != after.identity.vbios)
            throw std::runtime_error("Adapter or driver changed during editor read");
        if (!after.power_weights) throw std::runtime_error("Ceiling editor state unavailable");
        const auto& data = *after.power_weights;
        const bool editable = (data.maxwell_power || data.board_ceiling_available) && data.maxwell_current.has_value();
        report["editable"] = editable;
        report["draft_only"] = data.board_ceiling_available && !data.board_ceiling_readback;
        if (data.maxwell_current) {
            report["policy"] = data.maxwell_current->policy;
            report["editor_minimum_mw"] = data.maxwell_min_mw;
            report["editor_rated_mw"] = data.maxwell_rated_mw;
            report["editor_maximum_mw"] = data.maxwell_current->expected_max_mw;
        }
        bool ok = result.ok && !result.may_have_changed && editable;
        if (data.board_ceiling_available) {
            if (!data.board_ceiling_readback)
                throw std::runtime_error("Independent policy and NVML board readback unavailable or inconsistent");
            const auto& sample = *data.board_ceiling_readback;
            report["board_ceiling_readback"] = {
                {"request_source",sample.legacy_info_nvml_request?"nvml_with_legacy_info":"policy_and_nvml"},
                {"slot", sample.slot}, {"uuid", sample.uuid}, {"driver", sample.driver},
                {"vbios", sample.vbios}, {"image_sha256", sample.image_sha256},
                {"device_id", sample.device_id}, {"subsystem_id", sample.subsystem_id},
                {"architecture", sample.architecture}, {"policy", sample.policy},
                {"type", sample.type}, {"channel", sample.channel}, {"rated_mw", sample.rated_mw},
                {"minimum_mw", sample.minimum_mw}, {"maximum_mw", sample.maximum_mw},
                {"requested_mw", sample.requested_mw}, {"nvml_limit_mw", sample.requested_mw},
                {"nvml_minimum_mw", sample.minimum_mw}, {"nvml_maximum_mw", sample.maximum_mw}};
        }
        if (requested_mw) {
            if (!ok || !data.board_ceiling_available)
                throw std::runtime_error("No bound board-ceiling editor for this adapter");
            const auto& current = *data.maxwell_current;
            Command validate;
            validate.operation = Command::Operation::maxwell_power_preview;
            validate.maxwell_power_edit = std::make_shared<const MaxwellPowerEdit>(
                MaxwellPowerEdit{current.policy, current.expected_max_mw, *requested_mw});
            const auto validation = backend.execute(validate);
            const auto fresh = backend.read(false);
            if (!matches(fresh, slot, uuid) || std::string(before.identity.driver) != fresh.identity.driver ||
                std::string(before.identity.vbios) != fresh.identity.vbios || !fresh.power_weights)
                throw std::runtime_error("Adapter or driver changed during draft validation");
            const auto& checked = *fresh.power_weights;
            if (!checked.board_ceiling_readback || !data.board_ceiling_readback ||
                checked.board_ceiling_readback->image_sha256 != data.board_ceiling_readback->image_sha256 ||
                checked.board_ceiling_readback->requested_mw != data.board_ceiling_readback->requested_mw)
                throw std::runtime_error("Board readback changed during local draft validation");
            const auto& draft = checked.board_ceiling_draft;
            const bool matched = draft && draft->policy == current.policy &&
                draft->expected_max_mw == current.expected_max_mw && draft->requested_max_mw == *requested_mw;
            report["draft_validation"] = {{"requested_mw", *requested_mw}, {"accepted", validation.ok},
                {"message", validation.message}, {"may_have_changed", validation.may_have_changed},
                {"matched_draft", matched}, {"has_activation_preview", bool(checked.preview)}};
            ok = validation.ok && matched && !validation.may_have_changed &&
                checked.preview && checked.preview->ok && checked.preview->maxwell_edit &&
                checked.preview->maxwell_edit->requested_max_mw == *requested_mw;
            if(ok) report["expected_image_sha256"]=checked.preview->expected_image_sha256;
        }
        report["ok"] = ok;
    } catch (const std::exception& error) {
        report["error"] = error.what();
    }
    const auto closed = backend.prepare_close();
    report["close"] = {{"ok", closed.ok}, {"may_have_changed", closed.may_have_changed}};
    backend.close();
    const bool ok = report.at("ok").get<bool>() && closed.ok && !closed.may_have_changed;
    report["ok"] = ok;
    std::puts(report.dump(2).c_str());
    return ok ? 0 : 1;
}
}
int wmain(int argc,wchar_t** argv){
 const bool ceiling_editor=(argc==5||argc==7)&&std::wcscmp(argv[4],L"--ceiling-editor")==0;
 if(argc!=4&&!ceiling_editor){std::puts("Usage: power-weights-read-check CORE_DLL PCI_SLOT EXPECTED_UUID [--ceiling-editor [--validate-watts W]]");return 2;}
 std::optional<uint32_t> requested_mw;
 if(argc==7){
     const auto text=ascii(argv[6]);
     uint32_t watts=0;
     const auto parsed=std::from_chars(text.data(),text.data()+text.size(),watts);
     if(std::wcscmp(argv[5],L"--validate-watts")!=0 || parsed.ec!=std::errc{} ||
        parsed.ptr!=text.data()+text.size() || watts>UINT32_MAX/1000){
         std::puts("Expected --validate-watts followed by a whole watt value in range");
         return 2;
     }
     requested_mw=watts*1000;
 }
 const auto slot=ascii(argv[2]),uuid=ascii(argv[3]);auto backend=create_core_backend(argv[1]);std::string error;if(slot.empty()||uuid.empty()||!backend->open(slot,error)){std::printf("Open failed: %s\n",error.c_str());return 2;}
 if(ceiling_editor)return read_ceiling_editor(*backend,slot,uuid,requested_mw);
 ProfileJson report={{"slot",slot},{"uuid",uuid},{"hardware_write_requested",false},{"ok",false}};bool ok=false,changed=false;
 try{const auto initial=backend->read(false);if(!matches(initial,slot,uuid))throw std::runtime_error("Expected paired adapter identity mismatch");
  Command command;command.operation=Command::Operation::power_weights_read;const auto read=backend->execute(command);changed|=read.may_have_changed;report["read"]={{"ok",read.ok},{"may_have_changed",read.may_have_changed},{"message",read.message}};
  const auto live=backend->read(false);if(!matches(live,slot,uuid))throw std::runtime_error("Adapter identity changed after relationship read");const auto data=live.power_weights;if(!data)throw std::runtime_error("Relationship data unavailable");
  report["image"]={{"availability",static_cast<int>(data->image_availability)},{"stale",data->image_stale},{"message",data->image_message}};report["info"]={{"availability",static_cast<int>(data->info_availability)},{"stale",data->info_stale},{"message",data->info_message}};report["rows"]=ProfileJson::array();
  for(const auto& row:data->rows){ProfileJson item={{"index",row.index},{"type",row.type},{"target",row.target},{"eligible_for_preview",row.eligible_for_preview},{"stale",row.stale},{"message",row.message}};if(row.weight_raw)item["weight_raw"]=*row.weight_raw;report["rows"].push_back(std::move(item));}
  auto& firmware_rows=report["firmware_relationships"]=ProfileJson::array();
  for (const auto& row:data->image.relationships) {
   ProfileJson item={{"index",row.index},{"kind",row.kind},{"target",row.target},{"stale",data->image_stale}};
   if (row.weight_raw) item["weight_raw"]=*row.weight_raw;
   firmware_rows.push_back(std::move(item));
  }
  auto& definitions=report["firmware_power_policies"]=ProfileJson::array();
  for (const auto& policy:data->image.policies) {
   const bool driver_row=policy.index < data->report.policies.size() && (data->report.policy_mask & (uint32_t{1} << policy.index));
   if (!policy.metadata && !policy.bios_type && !driver_row) continue;
   ProfileJson item={{"policy",policy.index},{"bios_class",policy.bios_type},
     {"evidence",data->image_stale || data->info_stale ? "Awaiting fresh comparison" : firmware_power_policy_evidence(policy,data->report)}};
   const auto bounds=[](const PowerRelationshipTarget& row) -> ProfileJson {
    return {{"type",row.type},{"channel",row.channel},{"unit",row.unit ? "mA" : "mW"},
            {"minimum_raw",row.minimum},{"rated_raw",row.default_value},{"maximum_raw",row.maximum}};
   };
   if (!policy.header_roles.empty()) item["bios_header_roles"]=policy.header_roles;
   if (policy.metadata) item["bios"]=bounds(*policy.metadata);
   if (policy.index < data->report.policies.size() && data->report.policies[policy.index])
    item["driver"]=bounds(*data->report.policies[policy.index]);
   definitions.push_back(std::move(item));
  }
  report["source_references"]=ProfileJson::array();for(const auto& r:data->report.source_references){ProfileJson item={{"policy",r.policy},{"first",r.first},{"last",r.last},{"available",r.available},{"relationships",r.relationships},{"reason",r.reason}};if(r.enabled)item["enabled"]=*r.enabled;report["source_references"].push_back(std::move(item));}
  report["linked_references"]=ProfileJson::array();for(const auto& r:data->report.linked_references){ProfileJson item={{"policy",r.policy},{"relationship",r.relationship},{"available",r.available},{"reason",r.reason}};if(r.target)item["target"]=*r.target;report["linked_references"].push_back(std::move(item));}
  report["range_references"]=ProfileJson::array();for(const auto& r:data->report.range_references)report["range_references"].push_back({{"policy",r.policy},{"first",r.first},{"last",r.last},{"available",r.available},{"relationships",r.relationships},{"reason",r.reason}});
  auto selected=std::find_if(data->rows.begin(),data->rows.end(),[](const auto& r){return r.eligible_for_preview&&!r.stale&&r.weight_raw.has_value();});
  if(selected==data->rows.end())report["preview"]={{"attempted",false},{"message","No current qualified relationship weight available"}};
  else{const uint16_t before=*selected->weight_raw,after=before==65535?uint16_t(before-1):uint16_t(before+1);command.operation=Command::Operation::power_weights_preview;command.power_weight_requests=std::make_shared<const std::vector<PowerWeightRequest>>(std::vector<PowerWeightRequest>{{selected->index,after/4096.0,before}});const auto preview=backend->execute(command);changed|=preview.may_have_changed;report["preview"]={{"attempted",true},{"ok",preview.ok},{"may_have_changed",preview.may_have_changed},{"message",preview.message},{"index",selected->index},{"before_raw",before},{"after_raw",after}};
   const auto fresh=backend->read(false);if(!matches(fresh,slot,uuid))throw std::runtime_error("Adapter identity changed after preview");if(fresh.power_weights&&fresh.power_weights->preview){const auto& p=*fresh.power_weights->preview;report["preview"]["registry_added_count"]=p.registry_added.size();report["preview"]["image_sha256"]=p.image_sha256;report["preview"]["expected_image_sha256"]=p.expected_image_sha256;report["preview"]["registry_added"]=ProfileJson::array();for(const auto& value:p.registry_added)report["preview"]["registry_added"].push_back({{"name",ascii(value.name.c_str())},{"type",value.type},{"bytes",value.bytes.size()}});}}
  ok=read.ok&&!changed;
 }catch(const std::exception& e){report["error"]=e.what();}
 const auto closed=backend->prepare_close();changed|=closed.may_have_changed;report["close"]={{"ok",closed.ok},{"may_have_changed",closed.may_have_changed},{"message",closed.message}};backend->close();report["ok"]=ok&&closed.ok&&!changed;std::puts(report.dump(2).c_str());return report["ok"].get<bool>()?0:1;
}
