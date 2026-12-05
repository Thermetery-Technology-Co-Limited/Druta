// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core_client.h"
#include "power_weight_host.h"
#include "../src/core/sha256.h"
#include <cstdio>
#include <windows.h>

using namespace druta::ui;
namespace {
std::string ascii(const wchar_t* value) {
    std::string result;
    for (; *value; ++value) {
        if (*value > 127) throw std::runtime_error("Expected ASCII argument");
        result.push_back(static_cast<char>(*value));
    }
    return result;
}
ProfileJson sample(const BoardCeilingReadback& s) {
    return {{"request_source",s.legacy_info_nvml_request?"nvml_with_legacy_info":"policy_and_nvml"},
            {"slot",s.slot},{"uuid",s.uuid},{"driver",s.driver},{"vbios",s.vbios},
            {"image_sha256",s.image_sha256},{"device_id",s.device_id},{"subsystem_id",s.subsystem_id},
            {"architecture",s.architecture},{"policy",s.policy},{"type",s.type},{"channel",s.channel},
            {"minimum_mw",s.minimum_mw},{"rated_mw",s.rated_mw},{"maximum_mw",s.maximum_mw},
            {"requested_mw",s.requested_mw},{"nvml_limit_mw",s.requested_mw},
            {"nvml_minimum_mw",s.minimum_mw},{"nvml_maximum_mw",s.maximum_mw}};
}
void prepare(const wchar_t* core,const std::string& slot,const std::string& uuid,ProfileJson& report) {
    if (discover_weight_receipt({},slot,uuid)) throw std::runtime_error("Selected adapter already has a saved override");
    auto backend=create_core_backend(core);
    std::string error;
    if (!backend->open(slot,error)) throw std::runtime_error(error);
    Command cmd;
    cmd.operation=Command::Operation::maxwell_power_read;
    auto result=backend->execute(cmd);
    if (!result.ok) throw std::runtime_error(result.message);
    const auto initial=backend->read(false);
    if (!initial.power_weights || !initial.power_weights->board_ceiling_readback)
        throw std::runtime_error("Independent board and NVML readback unavailable");
    const auto before=*initial.power_weights->board_ceiling_readback;
    if (before.slot!=slot || before.uuid!=uuid || before.maximum_mw>UINT32_MAX-5000)
        throw std::runtime_error("Board identity or maximum outside the qualification range");
    report["before"]=sample(before);
    const MaxwellPowerEdit edit{before.policy,before.maximum_mw,before.maximum_mw+5000};
    cmd.operation=Command::Operation::maxwell_power_preview;
    cmd.maxwell_power_edit=std::make_shared<MaxwellPowerEdit>(edit);
    result=backend->execute(cmd);
    if (!result.ok) throw std::runtime_error(result.message);
    cmd.operation=Command::Operation::power_weights_prepare;
    cmd.enabled=true;
    result=backend->execute(cmd);
    if (!result.ok) throw std::runtime_error(result.message);
    const auto prepared=backend->read(false);
    if (!prepared.power_weights || !prepared.power_weights->receipt)
        throw std::runtime_error("Prepared receipt missing from service");
    const auto& receipt=*prepared.power_weights->receipt;
    report["receipt"]=receipt.id;
    const auto derived=derive_weight_receipt(receipt);
    if (!receipt.board_ceiling || !receipt.maxwell_power || receipt.phase!="prepared" ||
        !matches_board_ceiling(*receipt.board_ceiling,before,before.maximum_mw,before.image_sha256) ||
        receipt.maxwell_power->requested_max_mw!=edit.requested_max_mw || !derived.maxwell_plan.ok)
        throw std::runtime_error("Prepared receipt differs from the reviewed board edit");
    const auto& image=derived.maxwell_plan.expected_image;
    report["expected_image_sha256"]=druta::sha256_hex(image.data(),image.size());
    report["patches"]=ProfileJson::array();
    for (const auto& patch:derived.maxwell_plan.patches)
        report["patches"].push_back({{"offset",patch.offset},{"before",patch.before},{"after",patch.after}});
    const auto closed=backend->prepare_close();
    backend->close();
    if (!closed.ok || closed.may_have_changed) throw std::runtime_error("Backend did not close cleanly");
}
std::string digest(const std::vector<uint8_t>& bytes) {
    return druta::sha256_hex(bytes.data(),bytes.size());
}
ProfileJson feedback_sample(const PowerWeightCapture& c) {
    constexpr uint32_t policy=2;
    const auto geometry=firmware_feedback_geometry(c.layout);
    if(!geometry || c.feedback_control.size()!=geometry->control_bytes || c.info.size()!=c.layout.info_size)
        throw std::runtime_error("Feedback capture extent differs from expected geometry");
    const auto at=c.layout.policy_base+policy*c.layout.policy_stride;
    const auto integral=at+geometry->integral_offset;
    const auto word=[&](size_t i){return c.info.at(i)|(uint32_t(c.info.at(i+1))<<8);};
    uint32_t request=0;
    for(unsigned i=0;i<4;++i) request|=uint32_t(c.feedback_control.at(geometry->control_base+4+geometry->control_stride*policy+i))<<(8*i);
    return {{"policy",policy},{"slot",c.identity.slot},{"uuid",c.adapter.uuid},{"driver",c.adapter.driver},
            {"vbios",c.adapter.vbios},{"lower_raw",word(integral+2)},{"upper_raw",word(integral+4)},
            {"requested_mw",request},{"image_sha256",digest(c.image)},{"info_sha256",digest(c.info)},
            {"control_sha256",digest(c.feedback_control)}};
}
ProfileJson registry_rows(const PowerWeightRegistrySnapshot& rows) {
    auto result=ProfileJson::array();
    for(const auto& entry:rows)
        result.push_back({{"name",ascii(entry.name.c_str())},{"type",entry.type},{"bytes",entry.bytes}});
    return result;
}
bool trial_feedback(const PowerWeightReceipt& r) {
    return r.feedback_edit && r.feedback_edit->policy==2 && !r.feedback_edit->lower &&
           uint32_t(r.feedback_edit->requested_raw)+1==r.feedback_edit->expected_raw;
}
void prepare_feedback(const wchar_t* core,const std::string& slot,const std::string& uuid,ProfileJson& report) {
    if(discover_weight_receipt({},slot,uuid)) throw std::runtime_error("Selected adapter already has a saved override");
    const auto capture=capture_power_weights_from_core(core,slot,uuid,true,false,false,false,true);
    const auto before=feedback_sample(capture);
    const auto upper=before.at("upper_raw").get<uint16_t>();
    if(!upper || !capture.registry) throw std::runtime_error("Firmware feedback baseline incomplete");
    report["before"]=before;
    report["registry"]=registry_rows(*capture.registry);
    auto backend=create_core_backend(core);
    std::string error;
    if(!backend->open(slot,error)) throw std::runtime_error(error);
    Command cmd;
    cmd.operation=Command::Operation::firmware_feedback_preview;
    cmd.firmware_feedback_edit=std::make_shared<FirmwareFeedbackEdit>(FirmwareFeedbackEdit{2,upper,uint16_t(upper-1),false});
    auto result=backend->execute(cmd);
    if(!result.ok) throw std::runtime_error(result.message);
    auto state=backend->read(false);
    if(!state.power_weights || !state.power_weights->preview) throw std::runtime_error("Feedback preview unavailable");
    cmd.feedback_preview_sha256=state.power_weights->preview->expected_image_sha256;
    cmd.operation=Command::Operation::power_weights_prepare;
    cmd.enabled=true;
    result=backend->execute(cmd);
    if(!result.ok) throw std::runtime_error(result.message);
    state=backend->read(false);
    if(!state.power_weights || !state.power_weights->receipt) throw std::runtime_error("Missing feedback receipt");
    const auto& receipt=*state.power_weights->receipt;
    const auto derived=derive_weight_receipt(receipt);
    report["receipt"]=receipt.id;
    if(!trial_feedback(receipt) || receipt.phase!="prepared" || !matches_feedback_capture(receipt,derived,capture,true) ||
       !power_weight_verify_registry(receipt,*capture.registry,true))
        throw std::runtime_error("Prepared receipt differs from independent feedback baseline");
    report["expected_image_sha256"]=cmd.feedback_preview_sha256;
    report["patches"]=ProfileJson::array();
    for(const auto& patch:derived.plan.patches)
        report["patches"].push_back({{"offset",patch.offset},{"before",patch.before},{"after",patch.after}});
    const auto closed=backend->prepare_close();
    backend->close();
    if(!closed.ok || closed.may_have_changed) throw std::runtime_error("Backend did not close cleanly");
}
void read_phase(const wchar_t* core,const std::string& id,bool original,ProfileJson& report) {
    const auto receipt=read_weight_receipt({},id);
    if(trial_feedback(receipt)) {
        if(receipt.phase!=(original?"removed":"active") || receipt.uncertain)
            throw std::runtime_error(receipt.phase+" / "+receipt.message);
        const auto c=capture_power_weights_from_core(core,receipt.identity.slot,receipt.uuid,true,false,false,false,true);
        if(!matches_feedback_capture(receipt,derive_weight_receipt(receipt),c,original) || !c.registry ||
           !power_weight_verify_registry(receipt,*c.registry,original))
            throw std::runtime_error("Independent firmware feedback, ordinary requests or registry differs");
        report["phase"]=receipt.phase;
        report["sample"]=feedback_sample(c);
        report["registry"]=registry_rows(*c.registry);
        return;
    }
    if (!receipt.board_ceiling || !receipt.maxwell_power || receipt.phase!=(original?"removed":"active") ||
        receipt.uncertain) throw std::runtime_error(receipt.phase+" / "+receipt.message);
    const auto& before=*receipt.board_ceiling;
    const auto capture=capture_power_weights_from_core(core,before.slot,before.uuid,true,true,false,true);
    const auto derived=derive_weight_receipt(receipt);
    const auto& expected=original?receipt.image:derived.maxwell_plan.expected_image;
    if (capture.board_ceiling) report["sample"]=sample(*capture.board_ceiling);
    if (capture.registry) {
        report["registry"]=ProfileJson::array();
        for (const auto& entry:*capture.registry)
            report["registry"].push_back({{"name",ascii(entry.name.c_str())},{"type",entry.type},{"bytes",entry.bytes}});
    }
    if (!capture.board_ceiling || capture.image!=expected || !capture.registry ||
        !power_weight_verify_registry(receipt,*capture.registry,original) ||
        !matches_board_ceiling(*capture.board_ceiling,before,
            original?before.maximum_mw:receipt.maxwell_power->requested_max_mw,
            druta::sha256_hex(expected.data(),expected.size())))
        throw std::runtime_error("Independent receipt, firmware, registry or board readback differs");
    report["phase"]=receipt.phase;
}
}
int wmain(int argc,wchar_t** argv) {
    ProfileJson report={{"ok",false},{"pid",GetCurrentProcessId()}};
    try {
        // The shipping helper reopens its frontend with --gpu after recording its result.
        // The console qualification frontend is owned by the cycle script.
        if (argc>1 && !wcscmp(argv[1],L"--gpu")) return 0;
        if (argc==4 && !wcscmp(argv[1],L"--device-restart-child"))
            return device_restart_child(ascii(argv[2]),argv[3]);
        if (argc==6 && !wcscmp(argv[1],L"--weight-helper")) {
            const auto receipt=read_weight_receipt({},ascii(argv[2]));
            if ((!trial_feedback(receipt) && (!receipt.board_ceiling || !receipt.maxwell_power ||
                uint64_t(receipt.board_ceiling->maximum_mw)+5000!=receipt.maxwell_power->requested_max_mw)) ||
                (wcscmp(argv[3],L"apply") && wcscmp(argv[3],L"remove") &&
                 (wcscmp(argv[3],L"verify") || !receipt.restoring || receipt.phase!="remove_verifying")))
                throw std::runtime_error("Cycle requires a typed +5 W ceiling or one-unit upper feedback receipt");
        }
        if (argc==6 && (!wcscmp(argv[1],L"--weight-helper") || !wcscmp(argv[1],L"--weight-verify-child"))) {
            int code=1;
            return dispatch_power_weight_host(argc,argv,code)?code:1;
        }
        if (argc==5 && !wcscmp(argv[1],L"--prepare-plus-five"))
            prepare(argv[2],ascii(argv[3]),ascii(argv[4]),report);
        else if(argc==5 && !wcscmp(argv[1],L"--prepare-feedback-upper-minus-one"))
            prepare_feedback(argv[2],ascii(argv[3]),ascii(argv[4]),report);
        else if (argc==4 && (!wcscmp(argv[1],L"--active") || !wcscmp(argv[1],L"--restored")))
            read_phase(argv[2],ascii(argv[3]),!wcscmp(argv[1],L"--restored"),report);
        else throw std::runtime_error("Run the board_ceiling_cycle.ps1 qualification script");
        report["ok"]=true;
    } catch (const std::exception& error) { report["error"]=error.what(); }
    std::puts(report.dump().c_str());
    return report.at("ok").get<bool>()?0:1;
}
