// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "legacy_original_power_range.h"
#include "profile_io.h"
#include "../../src/core/sha256.h"
#include <windows.h>
#include <cstdio>
#include <fstream>
using namespace druta::ui;
namespace fs = std::filesystem;
using Json = ProfileJson;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"failed at %d: %s\n",__LINE__,#x); return 1; } } while(false)
int main() {
    const auto root=fs::temp_directory_path()/("druta-legacy-receipt-test-"+std::to_string(GetCurrentProcessId())+"-"+std::to_string(GetTickCount()));
    CHECK(fs::create_directory(root));
    struct Clean { fs::path root; ~Clean(){ std::error_code error; fs::remove_all(root,error); } } clean{root};
    const auto dir=root/"registry-overrides";
    fs::create_directory(dir);
    PowerWeightCapture capture;
    const VoltageScaffoldWindowsTarget target{"0000:01:00.0","PCI\\VEN_10DE&DEV_2482&SUBSYS_880E1043\\A",
        "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\0001"};
    capture.windows=target;
    auto observe=PowerWeightRegistrySnapshot{{L"romOverride00",3,{1,2}},{L"FixBlackScreenIssue",4,{1,0,0,0}}};
    capture.registry=PowerWeightRegistrySnapshot{observe.front()};
    auto read=[&](const std::wstring&){return observe;};
    auto recover=[&](){return legacy_original_power_image(capture,dir,read);};
    auto rejects=[&](){try{ recover(); return false;}catch(const std::exception&){return true;}};
    const std::vector<uint8_t> original(64,3), intermediate(64,4);
    capture.image.assign(64,5);
    auto hash=[](const auto& data){return druta::sha256_hex(reinterpret_cast<const uint8_t*>(data.data()),data.size());};
    const std::string folded="pci\\ven_10de&dev_2482&subsys_880e1043\\a";
    const auto pointer=dir/("active-"+hash(folded).substr(0,24)+".json");
    const std::string id1(32,'a'),id2(32,'b');
    const auto parent=dir/(id1+".json"), active=dir/(id2+".json");
    auto save=[](const fs::path& path,const Json& json){std::ofstream(path,std::ios::binary)<<json.dump();};
    auto rom=[](const fs::path& path,const auto& bytes){std::ofstream(path,std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()),bytes.size());};
    const Json identity={{"slot",target.slot},{"instance_id",target.instance_id},{"driver_key",target.driver_key}};
    const Json mid={{"romOverride00",{{"type",3},{"value","01"}}}};
    const Json now={{"romOverride00",{{"type",3},{"value","0102"}}},{"FixBlackScreenIssue",{{"type",4},{"value",1}}}};
    const Json ancestor={{"schema",1},{"state","active"},{"id",id1},{"target",identity},{"before",Json::object()},{"after",mid},
        {"before_image_sha256",hash(original)},{"after_image_sha256",hash(intermediate)},{"parent",nullptr}};
    Json leaf={{"schema",1},{"state","active"},{"id",id2},{"target",identity},{"before",mid},{"after",now},
        {"before_image_sha256",hash(intermediate)},{"after_image_sha256",hash(capture.image)},{"parent",parent.u8string()}};
    CHECK(!recover());
    save(pointer,{{"receipt",nullptr}});
    CHECK(!recover());
    save(pointer,{{"receipt",active.u8string()}});
    CHECK(rejects());
    save(parent,ancestor);
    save(active,leaf);
    rom(dir/(id1+".rom"),original);
    rom(dir/(id2+".rom"),intermediate);
    CHECK(recover()==original);
    auto invalid=leaf;
    invalid["target"]["slot"]="0000:02:00.0";
    save(active,invalid);
    CHECK(rejects());
    invalid=leaf;
    invalid["parent"]=active.u8string();
    save(active,invalid);
    CHECK(rejects());
    invalid["parent"]=(root/(id1+".json")).u8string();
    save(active,invalid);
    CHECK(rejects());
    save(active,leaf);
    auto bad=ancestor;
    bad["after_image_sha256"]=hash(original);
    save(parent,bad);
    CHECK(rejects());
    bad=ancestor;
    bad["before"]=mid;
    save(parent,bad);
    CHECK(rejects());
    save(parent,ancestor);
    rom(dir/(id1+".rom"),intermediate);
    CHECK(rejects());
    rom(dir/(id1+".rom"),original);
    observe.pop_back();
    CHECK(rejects());
    capture.registry=PowerWeightRegistrySnapshot{};
    observe={{L"FixBlackScreenIssue",4,{1,0,0,0}}};
    Json flag={{"schema",1},{"state","active"},{"id",id2},{"target",identity},{"before",Json::object()},
        {"after",{{"FixBlackScreenIssue",{{"type",4},{"value",1}}}}},{"changes",Json::object()},
        {"before_image_sha256",nullptr},{"after_image_sha256",nullptr},{"parent",nullptr}};
    save(active,flag);
    CHECK(recover()==capture.image);
    std::puts("Legacy power range receipt tests passed");
}
