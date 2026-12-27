// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "power_weight_receipt.h"
#include "legacy_original_power_range.h"
#include "profile_io.h"
#include "../src/core/sha256.h"
#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <regex>
#include <set>
#include <stdexcept>
#include <utility>
namespace druta::ui {
namespace {
using Json=ProfileJson;
void require(bool b,const char* s){if(!b)throw std::runtime_error(s);}
void win(bool b,const char* s){if(!b)throw std::runtime_error(std::string(s)+" (Windows error "+std::to_string(GetLastError())+")");}
std::string string(const Json& j,size_t cap,bool empty=false){require(j.is_string(),"Weight receipt string required");auto s=j.get<std::string>();require((empty||!s.empty())&&s.size()<=cap&&s.find('\0')==std::string::npos,"Weight receipt string invalid");return s;}
uint32_t number(const Json& j,uint32_t cap=UINT32_MAX){require(j.is_number_integer(),"Weight receipt integer required");if(j.is_number_unsigned()){auto n=j.get<uint64_t>();require(n<=cap,"Weight receipt integer out of range");return static_cast<uint32_t>(n);}auto n=j.get<int64_t>();require(n>=0&&static_cast<uint64_t>(n)<=cap,"Weight receipt integer out of range");return static_cast<uint32_t>(n);}
void keys(const Json& j,std::initializer_list<const char*> fields){require(j.is_object()&&j.size()==fields.size(),"Weight receipt schema invalid");for(auto f:fields)require(j.contains(f),"Weight receipt field missing");}
std::string hex(const std::vector<uint8_t>& b){static const char* digits="0123456789abcdef";std::string s;s.reserve(b.size()*2);for(auto c:b){s+=digits[c>>4];s+=digits[c&15];}return s;}
std::vector<uint8_t> unhex(const Json& j,size_t cap){auto s=string(j,cap*2,true);require(s.size()%2==0,"Weight receipt hex length invalid");auto nib=[](char c)->uint8_t{if(c>='0'&&c<='9')return static_cast<uint8_t>(c-'0');if(c>='a'&&c<='f')return static_cast<uint8_t>(c-'a'+10);throw std::runtime_error("Weight receipt canonical hex required");};std::vector<uint8_t> b(s.size()/2);for(size_t i=0;i<b.size();++i)b[i]=static_cast<uint8_t>((nib(s[2*i])<<4)|nib(s[2*i+1]));return b;}
std::string utf8(const std::wstring& s){require(s.size()<=32768&&s.find(L'\0')==std::wstring::npos,"Weight registry name invalid");if(s.empty())return {};int n=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,s.data(),static_cast<int>(s.size()),nullptr,0,nullptr,nullptr);require(n>0,"Weight registry name Unicode invalid");std::string out(static_cast<size_t>(n),0);win(WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,s.data(),static_cast<int>(s.size()),out.data(),n,nullptr,nullptr)==n,"Encode weight name");return out;}
std::wstring wide(const std::string& s){if(s.empty())return {};int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.data(),static_cast<int>(s.size()),nullptr,0);require(n>0,"Weight registry name UTF-8 invalid");std::wstring out(static_cast<size_t>(n),0);win(MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.data(),static_cast<int>(s.size()),out.data(),n)==n,"Decode weight name");return out;}
std::string fold(std::string s){for(auto& c:s)if(c>='A'&&c<='Z')c=static_cast<char>(c+'a'-'A');return s;}
bool managed(const std::string& s){static const std::regex re("^(romoverride[0-9a-f]{2}|vbios|enablegpufirmware)$");return std::regex_match(fold(s),re);}
void identity(const PowerWeightReceipt& r){static const std::regex id("^[0-9a-f]{32}$"),slot("^0000:[0-9a-f]{2}:[01][0-9a-f]\\.[0-7]$"),key(R"(^SYSTEM\\CurrentControlSet\\Control\\Class\\\{4d36e968-e325-11ce-bfc1-08002be10318\}\\[0-9]{4}$)",std::regex::icase);
 require(std::regex_match(r.id,id)&&std::regex_match(r.identity.slot,slot),"Weight receipt id/slot invalid");string(Json(r.uuid),160);require(r.windows.slot==r.identity.slot&&std::regex_match(r.windows.driver_key,key),"Weight receipt Windows target invalid");
 char prefix[64]{};std::snprintf(prefix,sizeof(prefix),"PCI\\VEN_10DE&DEV_%04X&SUBSYS_%08X",r.identity.device_id,r.identity.subsystem_id);const auto instance=fold(r.windows.instance_id),p=fold(prefix);require(instance.size()<=32768&&instance.find('\0')==std::string::npos&&instance.compare(0,p.size(),p)==0&&instance.size()>p.size()&&(instance[p.size()]=='&'||instance[p.size()]=='\\')&&instance.find('\\',p.size())!=std::string::npos,"Weight receipt Windows device differs from logical target");string(Json(r.phase),64);string(Json(r.message),8192,true);
}
Json parse(const std::string& bytes){require(!bytes.empty()&&bytes.size()<=power_weight_receipt_max_bytes,"Weight receipt size exceeds bound");std::vector<std::set<std::string>> stack;auto callback=[&](int depth,Json::parse_event_t event,Json& value){require(depth<=24,"Weight receipt JSON too deep");if(event==Json::parse_event_t::object_start)stack.emplace_back();else if(event==Json::parse_event_t::object_end)stack.pop_back();else if(event==Json::parse_event_t::key)require(stack.back().insert(value.get<std::string>()).second,"Weight receipt duplicate JSON key");return true;};return Json::parse(bytes,callback);}
std::string new_id(){static std::atomic<uint32_t> serial{0};FILETIME t{};GetSystemTimeAsFileTime(&t);char out[33]{};std::snprintf(out,sizeof(out),"%08x%08x%08x%08x",static_cast<unsigned>(t.dwHighDateTime),static_cast<unsigned>(t.dwLowDateTime),static_cast<unsigned>(GetCurrentProcessId()),static_cast<unsigned>(serial.fetch_add(1)));return out;}
template<size_t N>std::string bounded(const char(&s)[N]){const auto* e=static_cast<const char*>(std::memchr(s,0,N));require(e,"Weight adapter string unterminated");return {s,e};}
std::wstring directory(const std::wstring& input,bool create){const auto requested=input.empty()?power_weight_receipt_directory():input;require(!requested.empty()&&requested.find(L'\0')==std::wstring::npos,"Weight store directory invalid");const auto path=std::filesystem::absolute(requested).lexically_normal();if(create)std::filesystem::create_directories(path);const auto a=GetFileAttributesW(path.c_str());if(a!=INVALID_FILE_ATTRIBUTES)require((a&FILE_ATTRIBUTE_DIRECTORY)&&!(a&FILE_ATTRIBUTE_REPARSE_POINT),"Weight store must be a real directory");return path.wstring();}
std::wstring child(const std::wstring& dir,const std::wstring& file){return (std::filesystem::path(dir)/file).wstring();}
std::wstring active_path(const std::wstring& dir,const std::string& slot,const std::string& uuid){string(Json(slot),23);string(Json(uuid),160);const auto value=slot+"\n"+uuid;const auto digest=druta::sha256_hex(reinterpret_cast<const uint8_t*>(value.data()),value.size());return child(dir,L"active-"+std::wstring(digest.begin(),digest.end())+L".json");}
struct File {HANDLE h;explicit File(HANDLE x):h(x){}~File(){if(h!=INVALID_HANDLE_VALUE)CloseHandle(h);}File(const File&)=delete;File&operator=(const File&)=delete;};
struct StoreLock {File file;explicit StoreLock(const std::wstring& dir):file(CreateFileW(child(dir,L"store.lock").c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr)){win(file.h!=INVALID_HANDLE_VALUE,"Weight receipt store busy or unavailable");}};
std::optional<std::string> read_bytes(const std::wstring& path){File f(CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_OPEN_REPARSE_POINT,nullptr));if(f.h==INVALID_HANDLE_VALUE){const auto e=GetLastError();if(e==ERROR_FILE_NOT_FOUND||e==ERROR_PATH_NOT_FOUND)return {};win(false,"Open weight receipt");}BY_HANDLE_FILE_INFORMATION meta{};win(GetFileInformationByHandle(f.h,&meta)!=0,"Inspect weight receipt");require(!(meta.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)),"Weight receipt must be a regular direct-child file");LARGE_INTEGER size{};win(GetFileSizeEx(f.h,&size)!=0,"Size weight receipt");require(size.QuadPart>0&&size.QuadPart<=static_cast<LONGLONG>(power_weight_receipt_max_bytes),"Weight receipt file size invalid");std::string bytes(static_cast<size_t>(size.QuadPart),0);DWORD got=0;win(ReadFile(f.h,bytes.data(),static_cast<DWORD>(bytes.size()),&got,nullptr)!=0,"Read weight receipt");require(got==bytes.size(),"Weight receipt truncated");char c=0;win(ReadFile(f.h,&c,1,&got,nullptr)!=0,"Finish weight receipt read");require(!got,"Weight receipt grew during read");return bytes;}
void atomic_write(const std::wstring& path,const std::string& bytes,bool replace){require(bytes.size()<=power_weight_receipt_max_bytes,"Weight receipt exceeds storage bound");const auto tmp=path+L".tmp-"+wide(new_id());{File file(CreateFileW(tmp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr));win(file.h!=INVALID_HANDLE_VALUE,"Create weight journal temporary");try{DWORD wrote=0;win(WriteFile(file.h,bytes.data(),static_cast<DWORD>(bytes.size()),&wrote,nullptr)!=0&&wrote==bytes.size(),"Write weight journal");win(FlushFileBuffers(file.h)!=0,"Flush weight journal");}catch(...){CloseHandle(file.h);file.h=INVALID_HANDLE_VALUE;DeleteFileW(tmp.c_str());throw;}}
 if(!MoveFileExW(tmp.c_str(),path.c_str(),MOVEFILE_WRITE_THROUGH|(replace?MOVEFILE_REPLACE_EXISTING:0))){const auto e=GetLastError();DeleteFileW(tmp.c_str());SetLastError(e);win(false,"Commit weight journal");}}
Json pointer(const PowerWeightReceipt& r){return Json{{"format","druta.power-weight-active"},{"version",1},{"id",r.id},{"slot",r.identity.slot},{"uuid",r.uuid}};}
std::optional<std::string> pointer_id(const std::wstring& path,const std::string& slot,const std::string& uuid,
                                      std::string* predecessor=nullptr) {
 auto bytes=read_bytes(path);if(!bytes)return {};
 auto j=parse(*bytes);
 static const std::regex id_pattern("^[0-9a-f]{32}$");
 const auto version=number(j.at("version"));
 if(version==2) {
  keys(j,{"format","version","id","slot","uuid","predecessor"});
  const auto prior=string(j.at("predecessor"),32);
  require(std::regex_match(prior,id_pattern),"Invalid prior clock receipt id");
  if(predecessor)*predecessor=prior;
 } else {
  keys(j,{"format","version","id","slot","uuid"});
  require(version==1,"Unsupported weight pointer version");
 }
 require(string(j.at("format"),64)=="druta.power-weight-active"&&string(j.at("slot"),23)==slot&&
         string(j.at("uuid"),160)==uuid,"Weight active pointer identity invalid");
 const auto id=string(j.at("id"),32);
 require(std::regex_match(id,id_pattern),"Weight active receipt id invalid");
 return id;
}
}
namespace {
std::vector<PowerWeightRegistryPatch> clock_patches(const std::vector<uint8_t>& before,
                                                    const std::vector<uint8_t>& after) {
 require(before.size()==after.size(),"Clock planner changed ROM length");
 std::vector<PowerWeightRegistryPatch> patches;
 for(size_t i=0;i<before.size();) {
  if(before[i]==after[i]) { ++i; continue; }
  const size_t start=i;
  while(i<before.size()&&before[i]!=after[i]) ++i;
  patches.push_back({static_cast<uint32_t>(start),{before.begin()+start,before.begin()+i},
                     {after.begin()+start,after.begin()+i}});
 }
 return patches;
}

PowerWeightReceipt captured_receipt(const PowerWeightCapture& c) {
 require(c.image_availability==VoltagePolicyAvailability::available&&
         c.registry_availability==VoltagePolicyAvailability::available&&c.windows&&c.registry,
         "Current ROM and registry capture required");
 require(c.adapter.size==sizeof(c.adapter)&&c.target.size==sizeof(c.target)&&c.adapter.nvapi_ok&&
         c.adapter.nvapi_selected&&c.target.handle&&c.target.handle==c.adapter.nvapi_handle&&
         bounded(c.adapter.slot)==c.identity.slot&&bounded(c.target.slot)==c.identity.slot&&
         bounded(c.adapter.pairing_error).empty()&&c.adapter.nvapi_devid==c.identity.device_id&&
         c.adapter.nvapi_subsys==c.identity.subsystem_id&&c.target.device_id==c.identity.device_id&&
         c.target.subsystem_id==c.identity.subsystem_id&&c.target.architecture==c.identity.architecture,
         "Captured ROM target is not paired");
 PowerWeightReceipt r;
 r.id=new_id();r.uuid=bounded(c.adapter.uuid);r.identity=c.identity;r.windows=*c.windows;
 r.image=c.image;r.before=*c.registry;
 return r;
}
// Up to 16 performance states for each of three clock domains, two shared
// ratios, and the timing fields recognized in this build.
size_t maximum_clock_edits() { return 16*3 + 2 + pascal_timing_fields().size(); }
const char* domain_name(PascalClockDomain domain) {
 if(const auto* timing=pascal_timing_field(domain))return timing->key;
 switch(domain) {
  case PascalClockDomain::gpc:return "gpc";
  case PascalClockDomain::xbar:return "xbar";
  case PascalClockDomain::sys:return "sys";
  default:throw std::runtime_error("Unknown Pascal clock domain");
 }
}
PascalClockDomain domain_value(const Json& value) {
 const auto name=string(value,24);
 if(name=="gpc")return PascalClockDomain::gpc;
 if(name=="xbar")return PascalClockDomain::xbar;
 if(name=="sys")return PascalClockDomain::sys;
 for(const auto& field:pascal_timing_fields())if(name==field.key&&field.writable)return field.domain;
 throw std::runtime_error("Unknown or read-only Pascal clock or timing field");
}

constexpr const char* timing_word_keys[]{"config0","config1","config2","config3","config4","config5"};
void merge_timing_baseline(std::optional<PascalTimingSample>& baseline,const PascalTimingSample& sample) {
 require((sample.present&0x0a)==0x0a && !(sample.present&~0x3f),
         "Missing or unknown P0 timing controller words");
 if(!baseline){baseline=sample;return;}
 require(baseline->memory_mhz==sample.memory_mhz,"P0 memory clock changed between timing edits");
 for(unsigned word=0;word<std::size(timing_word_keys);++word) {
  const auto bit=1u<<word;
  if(!(sample.present&bit))continue;
  require(!(baseline->present&bit)||baseline->word(word)==sample.word(word),
          "P0 controller fingerprint changed between timing edits");
  baseline->set_word(word,sample.word(word));
 }
}

bool same_clock_field(const PascalClockEdit& a,const PascalClockEdit& b) {
 return a.domain==b.domain&&a.pstate==b.pstate;
}
bool same_clock_edits(const std::vector<PascalClockEdit>& a,const std::vector<PascalClockEdit>& b) {
 return std::equal(a.begin(),a.end(),b.begin(),b.end(),[](const auto& lhs,const auto& rhs) {
  return same_clock_field(lhs,rhs)&&lhs.expected==rhs.expected&&lhs.value==rhs.value&&lhs.timing_sample==rhs.timing_sample;
 });
}
bool same_registry(const PowerWeightRegistrySnapshot& a,const PowerWeightRegistrySnapshot& b) {
 if(a.size()!=b.size())return false;
 return std::all_of(a.begin(),a.end(),[&](const auto& lhs) {
  const auto name=fold(utf8(lhs.name));
  const auto found=std::find_if(b.begin(),b.end(),[&](const auto& rhs){return fold(utf8(rhs.name))==name;});
  return found!=b.end()&&lhs.type==found->type&&lhs.bytes==found->bytes;
 });
}
bool same_clock_target(const PowerWeightReceipt& a,const PowerWeightReceipt& b) {
 return a.uuid==b.uuid&&a.identity.slot==b.identity.slot&&a.identity.architecture==b.identity.architecture&&
        a.identity.device_id==b.identity.device_id&&a.identity.subsystem_id==b.identity.subsystem_id&&
        a.windows.slot==b.windows.slot&&a.windows.instance_id==b.windows.instance_id&&
        a.windows.driver_key==b.windows.driver_key;
}
bool revisable(const PowerWeightReceipt& active) {
 return active.is_pascal_clocks()&&active.phase=="active"&&!active.uncertain&&!active.restoring;
}
Json encode_clock_edits(const std::vector<PascalClockEdit>& edits) {
 Json out=Json::array();
 for(const auto& q:edits) {
  Json entry={{"domain",domain_name(q.domain)},{"pstate",q.pstate},{"before_raw",q.expected},{"after_raw",q.value}};
  if(q.timing_sample) {
   const auto& sample=*q.timing_sample;
   Json p0={{"memory_mhz",sample.memory_mhz}};
   for(unsigned word=0;word<std::size(timing_word_keys);++word)if(sample.present&(1u<<word))p0[timing_word_keys[word]]=sample.word(word);
   entry["p0"]=std::move(p0);
  }
  out.push_back(std::move(entry));
 }
 return out;
}
std::vector<PascalClockEdit> decode_clock_edits(const Json& rows) {
 require(rows.is_array()&&!rows.empty()&&rows.size()<=maximum_clock_edits(),"Clock receipt request inventory invalid");
 std::vector<PascalClockEdit> out;
 for(const auto& q:rows) {
  const auto domain=domain_value(q.at("domain"));
  std::optional<PascalTimingSample> timing;
  if(const auto* field=pascal_timing_field(domain)) {
   keys(q,{"domain","pstate","after_raw","before_raw","p0"});
   const auto& p0=q.at("p0");
   require(p0.is_object(),"Invalid P0 controller sample");
   PascalTimingSample sample{};
   sample.memory_mhz=static_cast<int>(number(p0.at("memory_mhz"),16383));
   sample.present=0;
   size_t matched=1;
   for(unsigned word=0;word<std::size(timing_word_keys);++word) {
    const auto* key=timing_word_keys[word];
    if(p0.contains(key)){sample.set_word(word,number(p0.at(key)));++matched;}
   }
   require(matched==p0.size()&&(sample.present&0x0a)==0x0a&&(sample.present&(1u<<field->word)),
           "P0 fingerprint contains unexpected or missing controller words");
   timing=sample;
  } else keys(q,{"domain","pstate","after_raw","before_raw"});
  const int pstate=q["pstate"].is_number_integer()&&q["pstate"]==-1?-1:static_cast<int>(number(q["pstate"],15));
  const uint32_t bound=timing?INT32_MAX:16383;
  out.push_back({domain,pstate,static_cast<int>(number(q["before_raw"],bound)),
                 static_cast<int>(number(q["after_raw"],bound)),timing});
 }
 return out;
}
}

std::optional<PascalTimingSample> receipt_timing_sample(const PowerWeightReceipt& r, PascalTimingPhase phase) {
 std::optional<PascalTimingSample> baseline;
 for(const auto* edits:{&r.previous_clocks,&r.clocks}) {
  for(const auto& edit:*edits) {
   const auto* field=pascal_timing_field(edit.domain);
   if(!field)continue;
   require(field->writable&&edit.timing_sample&&(edit.timing_sample->present&(1u<<field->word)),
           "Timing edit requires a writable field and its P0 controller word");
   merge_timing_baseline(baseline,*edit.timing_sample);
  }
 }
 if(!baseline||phase==PascalTimingPhase::original)return baseline;
 const auto& edits=phase==PascalTimingPhase::previous?r.previous_clocks:r.clocks;
 for(const auto& edit:edits)
  if(pascal_timing_field(edit.domain))*baseline=with_pascal_timing(*baseline,edit.domain,edit.value);
 return baseline;
}

bool matches_board_ceiling(const BoardCeilingReadback& s,const BoardCeilingReadback& b,
                          uint32_t maximum,const std::string& sha) {
 return !b.driver.empty()&&!b.vbios.empty()&&s.slot==b.slot&&s.uuid==b.uuid&&s.driver==b.driver&&
        s.vbios==b.vbios&&s.device_id==b.device_id&&s.subsystem_id==b.subsystem_id&&
        s.architecture==b.architecture&&s.policy==b.policy&&s.type==b.type&&s.channel==b.channel&&
        s.minimum_mw==b.minimum_mw&&s.rated_mw==b.rated_mw&&s.requested_mw==b.requested_mw&&
        s.maximum_mw==maximum&&s.image_sha256==sha&&s.legacy_info_nvml_request==b.legacy_info_nvml_request;
}
MaxwellPowerPlan plan_bound_board_ceiling(const std::vector<uint8_t>& bytes,const BoardCeilingReadback& b,
                                         const MaxwellPowerEdit& edit) {
 MaxwellPowerPlan plan;
 try {
  require(!b.slot.empty()&&!b.uuid.empty()&&!b.driver.empty()&&!b.vbios.empty()&&
          b.image_sha256==druta::sha256_hex(bytes.data(),bytes.size()),"Board baseline identity or image changed");
  const auto image=inspect_power_weight_image(bytes,b.device_id);
  require(image.ok&&image.selector_version&&b.policy<image.policies.size()&&b.policy==edit.policy,
          "Board maximum does not identify a recognized firmware policy");
  const auto& row=image.policies[b.policy];
  require(row.bios_type==1&&row.metadata&&row.maximum_offset&&row.index==b.policy&&
          row.metadata->unit==0&&row.metadata->type==b.type&&row.metadata->channel==b.channel&&
          row.metadata->minimum==b.minimum_mw&&row.metadata->default_value==b.rated_mw&&
          row.metadata->maximum==b.maximum_mw&&b.minimum_mw>0&&b.minimum_mw<=b.rated_mw&&
          b.rated_mw<=b.maximum_mw&&b.maximum_mw<=INT32_MAX&&b.minimum_mw<=b.requested_mw&&
          b.requested_mw<=b.maximum_mw&&edit.expected_max_mw==b.maximum_mw,
          "Reviewed board policy or bounds differ from firmware");
  require(edit.requested_max_mw>=b.rated_mw&&edit.requested_max_mw>=b.requested_mw&&
          edit.requested_max_mw<=INT32_MAX,"Proposed maximum cannot retain the current request or rated power");
  const auto at=*row.maximum_offset;
  require(at<=bytes.size()&&bytes.size()-at>=4,"Board maximum extends beyond firmware image");
  plan.selector_version=image.selector_version;plan.selector_oem=image.selector_oem;
  plan.policy=b.policy;plan.min_mw=b.minimum_mw;plan.rated_mw=b.rated_mw;
  plan.before_max_mw=b.maximum_mw;plan.after_max_mw=edit.requested_max_mw;plan.expected_image=bytes;
  if(plan.before_max_mw!=plan.after_max_mw){
   for(unsigned i=0;i<4;++i){
    const auto absolute=at+i;
    const auto value=static_cast<uint8_t>(plan.after_max_mw>>(8*i));
    if(bytes[absolute]==value)continue;
    if(plan.patches.empty()||plan.patches.back().offset+plan.patches.back().before.size()!=absolute)
     plan.patches.push_back({absolute,{},{}});
    auto& patch=plan.patches.back();
    patch.before.push_back(bytes[absolute]);patch.after.push_back(value);
    plan.expected_image[absolute]=value;
   }
  }
  plan.ok=true;
 }catch(const std::exception& error){plan.message=error.what();}
 return plan;
}
PowerWeightReceiptDerived derive_weight_receipt(const PowerWeightReceipt& r) {
 identity(r);
 require(r.image.size()>=32&&r.image.size()<=0xfa000,"Receipt ROM length invalid");
 require(r.before.size()<=258,"Registry inventory exceeds bound");
 std::set<std::string> names;
 for(const auto& v:r.before) {
  const auto name=utf8(v.name);
  require(managed(name)&&v.bytes.size()<=0x100000&&names.insert(fold(name)).second,"Registry baseline malformed");
 }
 PowerWeightReceiptDerived out;
 uint32_t version=0;uint8_t oem=0;
 std::vector<PowerWeightRegistryPatch> patches;
 if(r.feedback_edit){
  require(r.requests.empty() && r.clocks.empty() && r.previous_clocks.empty() && !r.maxwell_power && !r.board_ceiling &&
          !r.feedback_driver.empty() && !r.feedback_vbios.empty(),"Firmware feedback receipt contains unrelated or incomplete evidence");
  out.plan=plan_firmware_feedback(r.image,r.identity,r.layout,r.info,r.feedback_control,*r.feedback_edit);
  require(out.plan.ok,out.plan.message.c_str());
  const auto parsed=inspect_power_weight_image(r.image,r.identity.device_id);
  version=parsed.selector_version;oem=parsed.selector_oem;
  for(const auto& patch:out.plan.patches)patches.push_back({patch.offset,patch.before,patch.after});
 }else if(r.is_maxwell_power()) {
  require((r.board_ceiling||r.identity.architecture==3)&&r.requests.empty()&&r.clocks.empty()&&r.previous_clocks.empty()&&r.info.empty(),
          "Maxwell power receipt contains unrelated edits or INFO");
  require(r.image[0]==0x55&&r.image[1]==0xaa,
          "Live Maxwell power activation requires an unwrapped PCI ROM image");
  if(r.board_ceiling){
   const auto& b=*r.board_ceiling;
   require(b.slot==r.identity.slot&&b.uuid==r.uuid&&b.architecture==r.identity.architecture&&
           b.device_id==r.identity.device_id&&b.subsystem_id==r.identity.subsystem_id,"Board receipt target differs");
   out.maxwell_plan=plan_bound_board_ceiling(r.image,b,*r.maxwell_power);
  }else out.maxwell_plan=plan_maxwell_power_table(r.image,r.identity.architecture,r.identity.device_id,*r.maxwell_power);
  require(out.maxwell_plan.ok,out.maxwell_plan.message.c_str());
  require(out.maxwell_plan.expected_image.size()==r.image.size(),"Maxwell power planner changed ROM length");
  version=out.maxwell_plan.selector_version;oem=out.maxwell_plan.selector_oem;
  patches=out.maxwell_plan.patches;
 } else if(r.is_pascal_clocks()) {
  require(clock_override_architecture(r.identity.architecture)&&r.requests.empty()&&r.info.empty()&&r.clocks.size()<=maximum_clock_edits(),
          "Clock receipt geometry or architecture invalid");
  const auto table=inspect_pascal_clocks(r.image,r.identity.architecture);
  require(table.ok,table.message.c_str());
  require(table.device_id==r.identity.device_id,"Clock ROM PCI device differs from selected GPU");
  out.clock_plan=plan_pascal_clocks(r.image,r.clocks,r.identity.architecture);
  require(out.clock_plan.ok,out.clock_plan.message.c_str());
  if(!r.previous_clocks.empty()) {
   require(r.previous_clocks.size()<=maximum_clock_edits(),"Previous Pascal clock receipt geometry invalid");
   auto previous=plan_pascal_clocks(r.image,r.previous_clocks,r.identity.architecture);
   require(previous.ok,previous.message.c_str());
   require(previous.image!=r.image&&previous.image!=out.clock_plan.image,"Clock revision requires a distinct running image");
   out.clock_source_image=std::move(previous.image);
  }
  receipt_timing_sample(r,PascalTimingPhase::original);
  version=table.selector_version;oem=table.selector_oem;
  patches=clock_patches(r.image,out.clock_plan.image);
 } else {
  require(r.previous_clocks.empty()&&power_relationship_layout_supported(r.layout)&&r.info.size()==r.layout.info_size&&!r.requests.empty()&&r.requests.size()<=32,
          "Weight receipt evidence geometry invalid");
  out.plan=plan_power_relationship_weights(r.image,r.identity,r.layout,r.info,r.requests);
  require(out.plan.ok,out.plan.message.c_str());
  for(const auto& request:r.requests)require(request.expected_raw.has_value(),"Weight receipt request requires original raw baseline");
  if(!out.plan.patches.empty()) {
   const auto parsed=inspect_power_weight_image(r.image);
   version=parsed.selector_version;oem=parsed.selector_oem;
   for(const auto& p:out.plan.patches)patches.push_back({p.offset,p.before,p.after});
  }
 }
 if(patches.empty()) {
  if(r.is_maxwell_power())require(out.maxwell_plan.expected_image==r.image,
                                 "No-op Maxwell plan changed the complete image");
  out.after=r.before;
 }
 else {
  auto projection=project_power_weight_registry(r.before,r.image,version,oem,patches);
  if(r.is_maxwell_power())require(projection.expected_image==out.maxwell_plan.expected_image,
                                 "Maxwell registry projection differs from selected complete image");
  if(r.feedback_edit)require(out.plan.expected_image&&projection.expected_image==*out.plan.expected_image,
                             "Firmware feedback projection differs from reviewed image");
  out.after=std::move(projection.after);
 }
 std::set<std::string> issued;
 for(const auto& n:r.issued_names) {
  const auto key=fold(utf8(n));
  require(issued.insert(key).second&&!names.count(key)&&std::any_of(out.after.begin(),out.after.end(),
          [&](const auto& v){return fold(utf8(v.name))==key;}),"Issued registry name is not a derived owned addition");
 }
 return out;
}
PowerWeightReceipt make_feedback_receipt(const PowerWeightCapture& c,const FirmwareFeedbackEdit& edit){
 require(c.info_availability==VoltagePolicyAvailability::available && c.adapter.nvml_ok && c.adapter.nvml_selected,
         "Firmware feedback requires a paired adapter and verified INFO and CONTROL");
 auto r=captured_receipt(c);r.feedback_edit=edit;r.layout=c.layout;r.info=c.info;r.feedback_control=c.feedback_control;
 r.feedback_driver=bounded(c.adapter.driver);r.feedback_vbios=bounded(c.adapter.vbios);
 derive_weight_receipt(r);return r;
}
bool matches_feedback_capture(const PowerWeightReceipt& r,const PowerWeightReceiptDerived& d,const PowerWeightCapture& c,bool original){
 return r.feedback_edit && d.plan.expected_image && d.plan.expected_info &&
        c.image_availability==VoltagePolicyAvailability::available && c.info_availability==VoltagePolicyAvailability::available &&
        c.adapter.size==sizeof(c.adapter) && c.adapter.nvml_ok && c.adapter.nvml_selected &&
        r.feedback_driver==bounded(c.adapter.driver) && r.feedback_vbios==bounded(c.adapter.vbios) &&
        r.uuid==bounded(c.adapter.uuid) && r.identity.slot==c.identity.slot &&
        r.identity.device_id==c.identity.device_id && r.identity.subsystem_id==c.identity.subsystem_id &&
        r.identity.architecture==c.identity.architecture && c.layout.info_command==r.layout.info_command &&
        c.layout.info_size==r.layout.info_size && c.layout.policy_base==r.layout.policy_base &&
        c.layout.policy_stride==r.layout.policy_stride && c.feedback_control==r.feedback_control &&
        c.image==(original?r.image:*d.plan.expected_image) && c.info==(original?r.info:*d.plan.expected_info);
}
PowerWeightReceipt make_weight_receipt(const PowerWeightCapture& c,const std::vector<PowerWeightRequest>& requests) {
 require(c.info_availability==VoltagePolicyAvailability::available,"Complete weight INFO required");
 auto r=captured_receipt(c);r.layout=c.layout;r.info=c.info;r.requests=requests;
 const auto plan=plan_power_relationship_weights(r.image,r.identity,r.layout,r.info,r.requests);
 require(plan.ok,plan.message.c_str());
 for(auto& request:r.requests) {
  const auto found=std::find_if(plan.selected.begin(),plan.selected.end(),[&](const auto& s){return s.index==request.index;});
  require(found!=plan.selected.end(),"Weight request missing from plan");request.expected_raw=found->before_raw;
 }
 derive_weight_receipt(r);return r;
}
PowerWeightReceipt make_maxwell_power_receipt(const PowerWeightCapture& c,const MaxwellPowerEdit& edit) {
 auto r=captured_receipt(c);
 r.maxwell_power=edit;
 r.board_ceiling=c.board_ceiling;
 derive_weight_receipt(r);
 return r;
}
PowerWeightReceipt make_pascal_clock_receipt(const PowerWeightCapture& c,const std::vector<PascalClockEdit>& edits) {
 require(!edits.empty(),"Select at least one Pascal clock change");
 auto r=captured_receipt(c);r.clocks=edits;
 if(auto needed=receipt_timing_sample(r,PascalTimingPhase::original))
  require(c.timing_sample&&matches_pascal_timing(*c.timing_sample,*needed),"P0 controller timing or memory clock changed since review");
 derive_weight_receipt(r);return r;
}
PowerWeightReceipt revise_pascal_clock_receipt(const PowerWeightCapture& c,const PowerWeightReceipt& active,
                                               const std::vector<PascalClockEdit>& edits) {
 require(revisable(active),"Verify or restore the previous clock override before editing");
 const auto previous=derive_weight_receipt(active);
 if(auto inherited=receipt_timing_sample(active,PascalTimingPhase::applied))
  require(c.timing_sample&&matches_pascal_timing(*c.timing_sample,*inherited),"Editing this active timing override requires all of its previously reviewed CONFIG words at the original P0 memory clock. Read P0 BIOS timings again when those words are available.");
 auto r=captured_receipt(c);
 require(same_clock_target(active,r),"Clock revision target differs from the active override");
 require(c.image==previous.clock_plan.image&&c.image!=active.image,
         "The running image differs from the verified clock override");
 require(same_registry(active.before,r.before),"The clock override's original registry settings changed");
 const auto original=inspect_pascal_clocks(active.image,active.identity.architecture);
 auto timing_baseline=receipt_timing_sample(active,PascalTimingPhase::original);
 for(const auto& edit:edits) {
  if(!pascal_timing_field(edit.domain))continue;
  require(edit.timing_sample&&c.timing_sample&&matches_pascal_timing(*c.timing_sample,*edit.timing_sample),
          "P0 controller timing or memory clock changed since review");
  // The reviewed sample describes the running revision. Undo every active
  // timing edit in this sample before adding newly observed words to the
  // original baseline (including revisions of old tFAW-only receipts).
  auto original_sample=*edit.timing_sample;
  for(const auto& prior:active.clocks) {
   const auto* field=pascal_timing_field(prior.domain);
   if(field&&(original_sample.present&(1u<<field->word)))
    original_sample=with_pascal_timing(original_sample,prior.domain,prior.expected);
  }
  merge_timing_baseline(timing_baseline,original_sample);
 }
 const auto wanted=plan_pascal_clocks(c.image,edits,active.identity.architecture,&original);
 require(wanted.ok,wanted.message.c_str());
 require(wanted.image!=c.image,"The selected clocks already match the running image");

 // The restart loads from the original image. Stage all effective edits on that image.
 r.image=active.image;
 r.before=active.before;
 r.previous_clocks=active.clocks;
 r.clocks=active.clocks;
 for(auto& retained:r.clocks)if(pascal_timing_field(retained.domain))retained.timing_sample=timing_baseline;
 for(const auto& edit:edits) {
  const auto existing=std::find_if(r.clocks.begin(),r.clocks.end(),[&](const auto& row){return same_clock_field(row,edit);});
  auto rebased=edit;
  if(pascal_timing_field(edit.domain)) {
   rebased.expected=pascal_timing_value(*timing_baseline,edit.domain);
   rebased.timing_sample=timing_baseline;
  } else {
   const auto field=std::find_if(original.fields.begin(),original.fields.end(),[&](const auto& row) {
    return row.domain==edit.domain&&row.pstate==edit.pstate;
   });
   require(field!=original.fields.end(),"Selected clock field is missing from the original image");
   rebased.expected=field->current;
  }
  if(existing==r.clocks.end())r.clocks.push_back(rebased);
  else *existing=rebased;
 }
 const auto first=r.clocks.front();
 r.clocks.erase(std::remove_if(r.clocks.begin(),r.clocks.end(),[](const auto& row){return row.expected==row.value;}),r.clocks.end());
 if(r.clocks.empty())r.clocks.push_back(first);
 require(derive_weight_receipt(r).clock_plan.image==wanted.image,"Clock revision does not reproduce the reviewed edits");
 return r;
}
std::string encode_weight_receipt(const PowerWeightReceipt& r) {
 derive_weight_receipt(r);
 Json requests=Json::array(),before=Json::array(),issued=Json::array();
 for(const auto& v:r.before)before.push_back({{"name",utf8(v.name)},{"type",v.type},{"bytes",hex(v.bytes)}});
 for(const auto& n:r.issued_names)issued.push_back(utf8(n));
 Json j={{"version",r.previous_clocks.empty()?1:2},{"id",r.id},{"uuid",r.uuid},
         {"identity",{{"slot",r.identity.slot},{"architecture",r.identity.architecture},{"device_id",r.identity.device_id},{"subsystem_id",r.identity.subsystem_id}}},
         {"windows",{{"slot",r.windows.slot},{"instance_id",r.windows.instance_id},{"driver_key",r.windows.driver_key}}},
         {"image",hex(r.image)},{"before",before},{"phase",r.phase},{"message",r.message},{"issued_names",issued},
         {"refresh_requested",r.refresh_requested},{"uncertain",r.uncertain},{"restoring",r.restoring}};
 if(r.feedback_edit){
  const auto& edit=*r.feedback_edit;
  j["format"]="druta.firmware-feedback-default";j["driver"]=r.feedback_driver;j["vbios"]=r.feedback_vbios;
  j["control"]=hex(r.feedback_control);j["info"]=hex(r.info);
  j["layout"]={{"info_command",r.layout.info_command},{"info_size",r.layout.info_size},{"policy_base",r.layout.policy_base},{"policy_stride",r.layout.policy_stride}};
  requests.push_back({{"policy",edit.policy},{"expected_raw",edit.expected_raw},{"requested_raw",edit.requested_raw},{"lower",edit.lower}});
 }else if(r.is_maxwell_power()) {
  const auto& edit=*r.maxwell_power;
  requests.push_back({{"policy",edit.policy},{"expected_max_mw",edit.expected_max_mw},
                      {"requested_max_mw",edit.requested_max_mw}});
  j["format"]="druta.maxwell-power-receipt";
  if(r.board_ceiling){
   const auto& b=*r.board_ceiling;
   j["format"]="druta.board-ceiling-receipt";
   j["board"]={{"driver",b.driver},{"vbios",b.vbios},{"sha256",b.image_sha256},{"type",b.type},
               {"channel",b.channel},{"minimum",b.minimum_mw},{"rated",b.rated_mw},{"request",b.requested_mw}};
   if(b.legacy_info_nvml_request)j["board"]["request_source"]="nvml_with_legacy_info";
  }
 } else if(r.is_pascal_clocks()) {
  requests=encode_clock_edits(r.clocks);
  if(!r.previous_clocks.empty())j["previous_requests"]=encode_clock_edits(r.previous_clocks);
  j["format"]="druta.pascal-clock-session";
 } else {
  for(const auto& q:r.requests)requests.push_back({{"index",q.index},{"after_raw",power_weight_raw(q.multiplier)},{"before_raw",*q.expected_raw}});
  j["format"]="druta.power-weight-receipt";
  j["layout"]={{"info_command",r.layout.info_command},{"info_size",r.layout.info_size},{"policy_base",r.layout.policy_base},{"policy_stride",r.layout.policy_stride}};
  j["info"]=hex(r.info);
 }
 j["requests"]=std::move(requests);
 auto bytes=j.dump();require(bytes.size()<=power_weight_receipt_max_bytes,"Receipt exceeds serialization bound");return bytes;
}
PowerWeightReceipt decode_weight_receipt(const std::string& bytes) {
 auto j=parse(bytes);
 const auto format=string(j.at("format"),64);
 const bool feedback=format=="druta.firmware-feedback-default";
 const bool clock=format=="druta.pascal-clock-session";
 const bool ceiling=format=="druta.board-ceiling-receipt";
 const bool maxwell=ceiling||format=="druta.maxwell-power-receipt";
 const auto version=number(j.at("version"));
 require((clock&&(version==1||version==2))||((feedback||maxwell||format=="druta.power-weight-receipt")&&version==1),"Unsupported receipt format");
 if(feedback)keys(j,{"format","version","id","uuid","identity","windows","layout","image","info","control","driver","vbios","requests","before","phase","message","issued_names","refresh_requested","uncertain","restoring"});
 else if(clock&&version==2)keys(j,{"format","version","id","uuid","identity","windows","image","requests","previous_requests","before","phase","message","issued_names","refresh_requested","uncertain","restoring"});
 else if(ceiling)keys(j,{"format","version","id","uuid","identity","windows","image","requests","board","before","phase","message","issued_names","refresh_requested","uncertain","restoring"});
 else if(clock||maxwell)keys(j,{"format","version","id","uuid","identity","windows","image","requests","before","phase","message","issued_names","refresh_requested","uncertain","restoring"});
 else keys(j,{"format","version","id","uuid","identity","windows","layout","image","info","requests","before","phase","message","issued_names","refresh_requested","uncertain","restoring"});
 PowerWeightReceipt r;r.id=string(j["id"],32);r.uuid=string(j["uuid"],160);
 const auto& i=j["identity"];keys(i,{"slot","architecture","device_id","subsystem_id"});
 r.identity={string(i["slot"],23),number(i["architecture"]),number(i["device_id"],65535),number(i["subsystem_id"])};
 const auto& w=j["windows"];keys(w,{"slot","instance_id","driver_key"});
 r.windows={string(w["slot"],23),string(w["instance_id"],32768),string(w["driver_key"],512)};
 r.image=unhex(j["image"],0xfa000);
 require(j["requests"].is_array()&&!j["requests"].empty()&&j["requests"].size()<=((feedback||maxwell)?1u:clock?maximum_clock_edits():32u),"Receipt request inventory invalid");
 if(clock) {
  r.clocks=decode_clock_edits(j["requests"]);
  if(version==2)r.previous_clocks=decode_clock_edits(j["previous_requests"]);
 } else if(maxwell) {
  const auto& q=j["requests"][0];
  keys(q,{"policy","expected_max_mw","requested_max_mw"});
  r.maxwell_power=MaxwellPowerEdit{number(q["policy"]),number(q["expected_max_mw"]),number(q["requested_max_mw"])};
  if(ceiling){
   const auto& b=j["board"];
   if(b.contains("request_source")){
    keys(b,{"driver","vbios","sha256","type","channel","minimum","rated","request","request_source"});
    require(b["request_source"]=="nvml_with_legacy_info","Unknown board request source");
   }else keys(b,{"driver","vbios","sha256","type","channel","minimum","rated","request"});
   r.board_ceiling=BoardCeilingReadback{r.identity.slot,r.uuid,string(b["driver"],128),string(b["vbios"],128),
    string(b["sha256"],64),r.identity.device_id,r.identity.subsystem_id,r.identity.architecture,r.maxwell_power->policy,
    number(b["type"]),number(b["channel"]),number(b["minimum"]),number(b["rated"]),r.maxwell_power->expected_max_mw,
    number(b["request"]),b.contains("request_source")};
  }
 } else {
  const auto& l=j["layout"];keys(l,{"info_command","info_size","policy_base","policy_stride"});
  r.layout={number(l["info_command"]),number(l["info_size"]),number(l["policy_base"]),number(l["policy_stride"])};
  const auto geometry=firmware_feedback_geometry(r.layout);
  require(feedback?geometry.has_value():power_relationship_layout_supported(r.layout),"Receipt INFO geometry invalid");
  r.info=unhex(j["info"],r.layout.info_size);
  if(feedback){
   const auto& q=j["requests"][0];keys(q,{"policy","expected_raw","requested_raw","lower"});require(q["lower"].is_boolean(),"Feedback bound selector invalid");
   r.feedback_edit=FirmwareFeedbackEdit{number(q["policy"],31),static_cast<uint16_t>(number(q["expected_raw"],65535)),
                                       static_cast<uint16_t>(number(q["requested_raw"],65535)),q["lower"].get<bool>()};
   r.feedback_control=unhex(j["control"],geometry->control_bytes);r.feedback_driver=string(j["driver"],128);r.feedback_vbios=string(j["vbios"],128);
  }else for(const auto& q:j["requests"]) {
   keys(q,{"index","after_raw","before_raw"});
   r.requests.push_back({number(q["index"],31),double(number(q["after_raw"],65535))/4096.0,static_cast<uint16_t>(number(q["before_raw"],65535))});
  }
 }
 require(j["before"].is_array()&&j["before"].size()<=258,"Receipt registry inventory invalid");
 for(const auto& v:j["before"]) {
  keys(v,{"name","type","bytes"});r.before.push_back({wide(string(v["name"],256)),number(v["type"]),unhex(v["bytes"],0x100000)});
 }
 r.phase=string(j["phase"],64);r.message=string(j["message"],8192,true);
 require(j["issued_names"].is_array()&&j["issued_names"].size()<=256,"Receipt issued inventory invalid");
 for(const auto& n:j["issued_names"])r.issued_names.push_back(wide(string(n,256)));
 require(j["refresh_requested"].is_boolean()&&j["uncertain"].is_boolean()&&j["restoring"].is_boolean(),"Receipt journal Boolean required");
 r.refresh_requested=j["refresh_requested"].get<bool>();r.uncertain=j["uncertain"].get<bool>();r.restoring=j["restoring"].get<bool>();
 derive_weight_receipt(r);return r;
}
std::wstring power_weight_receipt_directory() {
 const auto n=GetEnvironmentVariableW(L"LOCALAPPDATA",nullptr,0);
 std::wstring root;
 if(n) {
  require(n>1&&n<=32768,"Invalid LOCALAPPDATA for weight journal");
  root.resize(n);
  const auto got=GetEnvironmentVariableW(L"LOCALAPPDATA",root.data(),n);
  require(got&&got<n,"LOCALAPPDATA changed during resolution");
  root.resize(got);
 } else {
  // XP x64 profiles can have a Local AppData shell folder without this environment variable.
  wchar_t folder[MAX_PATH]{};
  require(SUCCEEDED(SHGetFolderPathW(nullptr,CSIDL_LOCAL_APPDATA,nullptr,SHGFP_TYPE_CURRENT,folder))&&folder[0],
          "Cannot locate this account's local clock journal");
  root=folder;
 }
 return (std::filesystem::path(root)/L"Druta"/L"power-weights").wstring();
}
std::vector<uint8_t> original_power_range_image(const PowerWeightCapture& capture) {
 require(capture.registry_availability==VoltagePolicyAvailability::available && capture.registry &&
         capture.windows && capture.image_availability==VoltagePolicyAvailability::available,
         "Board power range provenance unavailable");
 const auto root=directory({},false);
 const auto legacy=legacy_original_power_image(capture);
 const auto has_image_override=[](const PowerWeightRegistrySnapshot& values){
  return std::any_of(values.begin(),values.end(),[](const auto& value){
   return _wcsicmp(value.name.c_str(),L"EnableGpuFirmware")!=0;
  });
 };
 const auto pointer=active_path(root,capture.identity.slot,capture.adapter.uuid);
 const auto id=pointer_id(pointer,capture.identity.slot,capture.adapter.uuid);
 if(legacy) {
  require(!id,"Competing active firmware receipts");
  return *legacy;
 }
 if(!id) {
  require(!has_image_override(*capture.registry),"Unowned image override");
  return capture.image;
 }
 const auto receipt=read_weight_receipt(root,*id);
 require(receipt.phase=="active" && !receipt.uncertain && !receipt.restoring &&
         receipt.identity.slot==capture.identity.slot && receipt.uuid==capture.adapter.uuid &&
         receipt.identity.architecture==capture.identity.architecture &&
         receipt.identity.device_id==capture.identity.device_id && receipt.identity.subsystem_id==capture.identity.subsystem_id &&
         receipt.windows.instance_id==capture.windows->instance_id && receipt.windows.driver_key==capture.windows->driver_key &&
         !has_image_override(receipt.before),"Unverified original image ownership");
 const auto derived=derive_weight_receipt(receipt);
 require(receipt.is_maxwell_power() || receipt.is_pascal_clocks() || derived.plan.expected_image,
         "Missing derived running image");
 const auto& expected=receipt.is_maxwell_power()?derived.maxwell_plan.expected_image:
     receipt.is_pascal_clocks()?derived.clock_plan.image:*derived.plan.expected_image;
 require(expected==capture.image && derived.after.size()==capture.registry->size(),"Running image or registry differs from receipt");
 for(const auto& value:derived.after) {
  require(std::any_of(capture.registry->begin(),capture.registry->end(),[&](const auto& observed){
   return _wcsicmp(value.name.c_str(),observed.name.c_str())==0 && value.type==observed.type && value.bytes==observed.bytes;
  }),"Registry value differs from receipt");
 }
 require(pointer_id(pointer,capture.identity.slot,capture.adapter.uuid)==id &&
         encode_weight_receipt(read_weight_receipt(root,*id))==encode_weight_receipt(receipt),
         "Original image journal changed during observation");
 return receipt.image;
}
std::wstring power_weight_receipt_path(const std::wstring& dir,const std::string& id){require(std::regex_match(id,std::regex("^[0-9a-f]{32}$")),"Weight receipt path id invalid");return child(directory(dir,false),L"receipt-"+wide(id)+L".json");}
std::wstring power_weight_operation_lock_path(const std::wstring& dir,const std::string& id) {
 require(std::regex_match(id,std::regex("^[0-9a-f]{32}$")),"Weight operation lock id invalid");
 // A protected boot enrollment can outlive the ordinary per-user receipt folder.
 return child(directory(dir,true),L"operation-"+wide(id)+L".lock");
}
PowerWeightReceipt read_weight_receipt(const std::wstring& dir,const std::string& id){auto bytes=read_bytes(power_weight_receipt_path(dir,id));require(bytes.has_value(),"Weight receipt not found");auto r=decode_weight_receipt(*bytes);require(r.id==id,"Weight receipt filename/id mismatch");return r;}
std::wstring registry_override_pointer_path(const std::wstring& dir,const std::string& instance_id) {
 const auto id=fold(instance_id);
 return child(dir,L"active-"+wide(druta::sha256_hex(reinterpret_cast<const uint8_t*>(id.data()),id.size()).substr(0,24))+L".json");
}
std::string active_registry_override(const std::wstring& dir,const PowerWeightReceipt& r) {
 const auto store=std::filesystem::path(directory(dir,false)).parent_path()/L"registry-overrides";
 const auto bytes=read_bytes(registry_override_pointer_path(store.wstring(),r.windows.instance_id));
 if(!bytes)return {};
 const auto pointer=parse(*bytes);
 require(pointer.is_object()&&pointer.contains("receipt"),"Druta's saved registry state is malformed");
 if(pointer["receipt"].is_null())return {};
 try {
  const auto saved=read_profile(wide(pointer["receipt"].get<std::string>()),16u*1024u*1024u);
  const auto definitions=saved.find("scaffold_changes");
  if(definitions!=saved.end()&&!definitions->empty())return "the voltage offset definitions";
 } catch(const std::exception&) {} // only its name is unknown
 return "an override of the BIOS fields and driver settings";
}
std::string weight_override_name(const PowerWeightReceipt& r) {
 return r.is_pascal_clocks()?"an override of the firmware clocks or memory timings":
        r.feedback_edit?"an override of the firmware feedback default":
        r.is_maxwell_power()?"an override of the board power maximum":"an override of the power relationship weights";
}
std::string override_conflict(const std::string& name,bool removing) {
 if(!removing)return "This GPU already has "+name+". Remove it before you apply this change";
 if(name.empty())return "BIOS override records that Druta did not write follow the ones to remove. Remove those first: the driver "
                        "ignores every record behind a missing number";
 return "This GPU also has "+name+", which was written later. Remove it first, then this override";
}
namespace {
void require_no_registry_override(const std::wstring& root,const PowerWeightReceipt& r) {
 const auto name=active_registry_override(root,r);
 if(!name.empty())throw std::runtime_error(override_conflict(name,false));
}
}
void create_weight_receipt(const std::wstring& dir,const PowerWeightReceipt& r){require(r.previous_clocks.empty(),"Clock revisions must replace their verified active receipt");const auto bytes=encode_weight_receipt(r);const auto root=directory(dir,true);StoreLock lock(root);const auto active=active_path(root,r.identity.slot,r.uuid);require(!pointer_id(active,r.identity.slot,r.uuid),"An active weight receipt already exists for this adapter");require_no_registry_override(root,r);atomic_write(power_weight_receipt_path(root,r.id),bytes,false);atomic_write(active,pointer(r).dump(),false);}
void replace_pascal_clock_receipt(const std::wstring& dir,const PowerWeightReceipt& active,
                                  const PowerWeightReceipt& replacement) {
 require(revisable(active)&&replacement.is_pascal_clocks()&&replacement.phase=="prepared"&&
         replacement.issued_names.empty()&&!replacement.refresh_requested&&!replacement.uncertain&&
         !replacement.restoring&&active.id!=replacement.id,"Clock revision requires an unused prepared receipt");
 require(same_clock_target(active,replacement)&&active.image==replacement.image&&
         same_registry(active.before,replacement.before)&&same_clock_edits(active.clocks,replacement.previous_clocks),
         "Clock revision does not preserve the active target and original settings");
 const auto previous_bytes=encode_weight_receipt(active);
 const auto bytes=encode_weight_receipt(replacement);
 const auto root=directory(dir,false);

 // A helper may already be verifying or restoring the previous receipt. Use
 // its existing lock before comparing or replacing the active pointer.
 File operation(CreateFileW(power_weight_operation_lock_path(root,active.id).c_str(),GENERIC_READ|GENERIC_WRITE,
                            0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_DELETE_ON_CLOSE,nullptr));
 win(operation.h!=INVALID_HANDLE_VALUE,"The active clock override is in use or its lock cannot be opened");
 StoreLock lock(root);
 const auto path=active_path(root,active.identity.slot,active.uuid);
 require(pointer_id(path,active.identity.slot,active.uuid)==std::optional<std::string>(active.id)&&
         encode_weight_receipt(read_weight_receipt(root,active.id))==previous_bytes,
         "The active clock override changed. Read it again before applying changes");
 require_no_registry_override(root,replacement);
 atomic_write(power_weight_receipt_path(root,replacement.id),bytes,false);
 auto next=pointer(replacement);
 next["version"]=2;next["predecessor"]=active.id;
 atomic_write(path,next.dump(),true);
}
bool unused_clock_preparation(const PowerWeightReceipt& r) {
 // "writing" is published before the first write intent. Every dispatch first persists its name and uncertainty.
 return r.is_pascal_clocks() && (r.phase=="prepared" || r.phase=="writing") && r.issued_names.empty() &&
        !r.refresh_requested && !r.uncertain && !r.restoring;
}
void abandon_prepared_clock_receipt(const std::wstring& dir,const PowerWeightReceipt& prepared) {
 require(unused_clock_preparation(prepared),"Clock trial has already started");
 const auto root=directory(dir,false);
 StoreLock lock(root);
 const auto path=active_path(root,prepared.identity.slot,prepared.uuid);
 std::string predecessor;
 require(pointer_id(path,prepared.identity.slot,prepared.uuid,&predecessor)==prepared.id&&
         encode_weight_receipt(read_weight_receipt(root,prepared.id))==encode_weight_receipt(prepared),
         "Clock preview has changed since preparation");
 if(prepared.previous_clocks.empty()) {
  require(predecessor.empty(),"Unexpected prior clock receipt");
  win(DeleteFileW(path.c_str())!=0,"Retire unused clock preview");
  return;
 }
 require(!predecessor.empty(),"This older clock revision requires manual verification");
 const auto prior=read_weight_receipt(root,predecessor);
 require(revisable(prior)&&prior.id!=prepared.id&&same_clock_target(prior,prepared)&&prior.image==prepared.image&&
         same_registry(prior.before,prepared.before)&&same_clock_edits(prior.clocks,prepared.previous_clocks),
         "Previous clock session no longer matches the canceled revision");
 atomic_write(path,pointer(prior).dump(),true);
}
void save_weight_receipt(const std::wstring& dir,const PowerWeightReceipt& r){const auto bytes=encode_weight_receipt(r);const auto root=directory(dir,true);StoreLock lock(root);require(pointer_id(active_path(root,r.identity.slot,r.uuid),r.identity.slot,r.uuid)==std::optional<std::string>(r.id),"Weight journal is not the active receipt");const auto previous=read_weight_receipt(root,r.id);require(previous.identity.slot==r.identity.slot&&previous.uuid==r.uuid,"Weight journal identity changed");auto original=previous,updated=r;original.phase=updated.phase;original.message=updated.message;original.issued_names=updated.issued_names;original.refresh_requested=updated.refresh_requested;original.uncertain=updated.uncertain;original.restoring=updated.restoring;require(encode_weight_receipt(original)==bytes,"Weight journal immutable evidence changed");atomic_write(power_weight_receipt_path(root,r.id),bytes,true);}
std::optional<PowerWeightReceipt> discover_weight_receipt(const std::wstring& dir,const std::string& slot,const std::string& uuid){const auto root=directory(dir,false);if(GetFileAttributesW(root.c_str())==INVALID_FILE_ATTRIBUTES){const auto e=GetLastError();if(e==ERROR_FILE_NOT_FOUND||e==ERROR_PATH_NOT_FOUND)return {};win(false,"Inspect weight store");}StoreLock lock(root);const auto id=pointer_id(active_path(root,slot,uuid),slot,uuid);if(!id)return {};auto r=read_weight_receipt(root,*id);require(r.identity.slot==slot&&r.uuid==uuid,"Active weight receipt target mismatch");return r;}
std::vector<PowerWeightReceipt> active_weight_receipts(const std::wstring& dir,const std::string& slot) {
 const auto root=directory(dir,false);
 std::vector<PowerWeightReceipt> found;
 if (!std::filesystem::exists(root)) return found;
 for (const auto& entry : std::filesystem::directory_iterator(root)) {
  const auto name=entry.path().filename().wstring();
  static const std::wregex pattern(L"active-[0-9a-f]{64}\\.json");
  if (!std::regex_match(name,pattern)) continue;
  const auto bytes=read_bytes(entry.path().wstring());
  if (!bytes) continue;
  const auto pointer=parse(*bytes);
  const auto stored_slot=string(pointer.at("slot"),23);
  if (!slot.empty() && stored_slot!=slot) continue;
  const auto uuid=string(pointer.at("uuid"),160);
  require(active_path(root,stored_slot,uuid)==entry.path().wstring(),"Clock recovery pointer filename differs from identity");
  auto receipt=discover_weight_receipt(root,stored_slot,uuid);
  if (receipt) found.push_back(std::move(*receipt));
 }
 return found;
}
namespace {
std::vector<PowerWeightReceipt> receipts_elsewhere(const std::wstring& dir,const std::string& slot,const std::string& uuid) {
 auto found=active_weight_receipts(dir,{});
 found.erase(std::remove_if(found.begin(),found.end(),[&](const auto& r){
  return r.uuid!=uuid||r.identity.slot==slot||r.is_pascal_clocks();}),found.end());
 return found;
}
}
bool weight_receipt_elsewhere(const std::wstring& dir,const std::string& slot,const std::string& uuid) {
 return !uuid.empty()&&!receipts_elsewhere(dir,slot,uuid).empty();
}
std::optional<PowerWeightReceipt> move_weight_receipt(const std::wstring& dir,const VoltageScaffoldWindowsTarget& now,const std::string& uuid) {
 auto found=receipts_elsewhere(dir,now.slot,uuid);
 found.erase(std::remove_if(found.begin(),found.end(),[&](const auto& r){
  return fold(r.windows.instance_id)!=fold(now.instance_id)||fold(r.windows.driver_key)!=fold(now.driver_key);}),found.end());
 if(found.empty())return {};
 require(found.size()==1,"Several saved overrides describe this GPU at other PCI slots");
 auto moved=found.front();
 moved.id=new_id();moved.identity.slot=moved.windows.slot=now.slot;
 if(moved.board_ceiling)moved.board_ceiling->slot=now.slot;
 const auto bytes=encode_weight_receipt(moved);
 const auto root=directory(dir,false);
 StoreLock lock(root);
 const auto path=active_path(root,now.slot,uuid);
 require(!pointer_id(path,now.slot,uuid),"An active weight receipt already exists for this adapter");
 // A copy under its own id: whichever pointer a crash leaves still names a complete receipt.
 atomic_write(power_weight_receipt_path(root,moved.id),bytes,false);
 atomic_write(path,pointer(moved).dump(),false);
 win(DeleteFileW(active_path(root,found.front().identity.slot,uuid).c_str())!=0,"Retire the pointer of the previous PCI slot");
 return moved;
}
std::vector<PowerWeightReceipt> active_clock_receipts(const std::wstring& dir,const std::string& slot) {
 auto found=active_weight_receipts(dir,slot);
 found.erase(std::remove_if(found.begin(),found.end(),[](const auto& r){return !r.is_pascal_clocks();}),found.end());
 return found;
}
bool clear_active_weight_receipt(const std::wstring& dir,const PowerWeightReceipt& r){derive_weight_receipt(r);require(r.phase=="removed"&&!r.uncertain,"Only verified removal may clear active weight receipt");const auto root=directory(dir,false);StoreLock lock(root);const auto path=active_path(root,r.identity.slot,r.uuid);const auto id=pointer_id(path,r.identity.slot,r.uuid);if(!id)return false;require(*id==r.id,"Refusing to clear another active weight receipt");const auto saved=read_weight_receipt(root,r.id);require(encode_weight_receipt(saved)==encode_weight_receipt(r),"Persist completed removal before clearing active pointer");win(DeleteFileW(path.c_str())!=0,"Clear active weight pointer");return true;}
}
