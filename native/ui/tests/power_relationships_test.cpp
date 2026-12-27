// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "power_relationships.h"
#define main unused_power_relationship_rom_fixture_main
#include "vbios_voltage_graph_test.cpp"
#undef main
#include <limits>
#include <set>
namespace {
struct PowerCase {std::vector<uint8_t> image,info;PowerRelationshipIdentity identity{"0000:39:00.0",7,0x99aa,0x12345678};};
PowerCase power_case(uint8_t header=0x38){PowerCase c;c.image=fixture(true,0x99aa);constexpr uint32_t table=object_vfe;
 dword(c.image,0x22c,table-0x1000);dword(c.image,0x2210+120,0x13);std::fill_n(c.image.begin()+table,header+32*0x66+32*18,uint8_t{0});
 c.image[table]=0x40;c.image[table+1]=header;c.image[table+2]=0x66;c.image[table+3]=32;c.image[table+4]=18;c.image[table+5]=32;
 const auto policy=[&](uint32_t index,uint8_t kind,uint32_t flags,uint8_t channel,uint32_t lo,uint32_t def,uint32_t hi){const auto at=table+header+0x66*index;c.image[at]=kind;dword(c.image,at+1,flags);c.image[at+5]=channel;dword(c.image,at+13,lo);dword(c.image,at+17,def);dword(c.image,at+21,hi);};
 policy(9,11,0xa5a50001,9,1,45000,45000);policy(2,1,0xf0000000,3,5,100,300);
 const auto base=table+header+32*0x66;c.image[base]=0x81;c.image[base+1]=9;word(c.image,base+2,4096);c.image[base+31*18]=1;c.image[base+31*18+1]=2;word(c.image,base+31*18+2,6144);
 c.info.resize(20512);dword(c.info,4,(1u<<9)|(1u<<2)|(1u<<0)|(1u<<1)|(1u<<3));dword(c.info,0x41cc,(1u<<0)|(1u<<31));
 const auto row=[&](uint32_t index,uint32_t format,uint32_t type,uint32_t channel,uint32_t unit,uint32_t lo,uint32_t def,uint32_t hi){const auto at=0xcc+0x104*index;dword(c.info,at,format);dword(c.info,at+4,type|(channel<<8)|(unit<<16));dword(c.info,at+8,lo);dword(c.info,at+12,def);dword(c.info,at+16,hi);};
 row(9,0x40,30,9,1,1,45000,45000);row(2,0x30,0,3,0,5,100,300);row(0,0x40,0,0,0,1,2,3);row(1,0x30,32,0,0,1,2,3);row(3,0x40,33,0,0,1,2,3);
 c.info[0x41d0+1]=9;word(c.info,0x41d0+6,4096);c.info[0x41d0+31*0x24+1]=2;word(c.info,0x41d0+31*0x24+6,6144);
 c.info[0xcc+0xb9]=1;word(c.info,0xcc+0xbc,0);word(c.info,0xcc+0xbe,0);word(c.info,0xcc+0x104+0x34,31);word(c.info,0xcc+3*0x104+0x34,31);word(c.info,0xcc+3*0x104+0x36,31);c.info[0x5000]=0xab;return c;}
void short_v30_tests() {
 const struct {
  PowerRelationshipLayout layout;
  size_t relationship_base;
 } packets[] = {
  {{0x2080a618,20000,0xcc,0xfc},0x3fd0},
  {{0x20802618, 5008,0x34,0x74},0x0eb8},
  {{0x20802618, 5520,0x3c,0x84},0x10c0},
  {{0x2080a618,20512,0xcc,0x104},0x41d0},
  {{0x2080a618, 7724,0x58,0xc8},0x195c},
  {{0x2080a618, 8620,0x58,0xe4},0x1cdc},
  {{0x2080a618, 8632,0x58,0xe4},0x1cdc},
 };
 const PowerRelationshipIdentity identity{"0000:7b:00.0",6,0x5678,0xbeef0001};
 // Put the table near the end of its owner so a bogus relationship count
 // cannot be mistaken for another table or data beyond the image.
 constexpr size_t table=0x5e00,first=table+0x2c,second=first+0x42,relation=second+0x42;
 auto rom=fixture(false,0x5678);
 dword(rom,0x22c,table);
 const uint8_t header[]={0x30,0x2c,0x42,2,0,0,0,0,14,2};
 std::copy(std::begin(header),std::end(header),rom.begin()+table);
 rom[first]=1;rom[first+1]=9;
 dword(rom,first+2,100000);dword(rom,first+6,260000);dword(rom,first+10,320000);
 rom[second]=0x15;rom[second+1]=7;
 dword(rom,second+2,20000);dword(rom,second+6,350780);dword(rom,second+10,390000);
 rom[relation]=1;rom[relation+1]=1;word(rom,relation+2,4096);
 rom[relation+14]=2;rom[relation+15]=1;word(rom,relation+16,0xbeef);

 const auto parsed=inspect_power_weight_image(rom);
 check(parsed.ok&&parsed.relationships_available&&parsed.policies.size()==2&&parsed.relationships.size()==2,
       "Read both short V30 policies and their following relationship records");
 if(!parsed.ok||!parsed.relationships_available)return;
 check(parsed.policies[0].bios_type==1&&parsed.policies[1].bios_type==5&&parsed.relationships[0].qualified,
       "The next record's class bits do not alter the current policy");
 check(parsed.relationships[1].kind==2 && !parsed.relationships[1].weight_raw && !parsed.relationships[1].qualified,
       "Opaque firmware relationship payloads have no decoded weight");
 for (const auto& packet : packets) {
  const auto& layout=packet.layout;
  const bool legacy=layout.info_command==0x20802618;
  const bool compact=layout.info_size==20000;
  const bool has_source_range=compact || layout.info_size==20512;
  const size_t target_info=layout.policy_base+layout.policy_stride;
  const size_t relation_info=packet.relationship_base;
  const size_t weight_offset=legacy?4:6;
  std::vector<uint8_t> info(layout.info_size);
  dword(info,4,3);
  dword(info,relation_info-4,3);
  info[layout.policy_base]=0x30;
  if(has_source_range)info[layout.policy_base+(compact?0xb1:0xb9)]=1;
  info[target_info]=0x30;info[target_info+4]=4;info[target_info+5]=7;info[target_info+6]=1;
  dword(info,target_info+8,20000);dword(info,target_info+12,350780);dword(info,target_info+16,390000);
  info[relation_info+1]=1;word(info,relation_info+weight_offset,4096);
  word(info,relation_info+(legacy?6:4),0xa55a);
  info[relation_info+0x24]=1;info[relation_info+0x24+1]=1;
  info.back()=0x5a;
  if (layout.info_size==8632) {
   dword(info,0x21ac,3);
   dword(info,0x21b0,1u<<1);
   dword(info,0x21b4,1u<<2);
  }

  const auto report=decode_power_relationships(layout,info);
  check(report.available&&report.relationships.size()==2&&report.relationships[0].weight_raw==4096&&
        report.relationships[0].target==1,"Decoded INFO layouts expose the short V30 weight and target");
  if(has_source_range)check(report.source_references.size()==1&&
        report.source_references.front().relationships==std::vector<uint32_t>{0},"A618 INFO also decodes the source range");
  const std::vector<PowerWeightRequest> requests={{0,4095.0/4096,4096}};
  const auto plan=plan_power_relationship_weights(rom,identity,layout,info,requests);
  check(plan.ok&&plan.patches.size()==1&&plan.patches.front().offset==relation+2,
        "Matching V30 weight and target qualify for override Preview");
  auto incomplete=info;
  incomplete.pop_back();
  check(!plan_power_relationship_weights(rom,identity,layout,incomplete,requests).ok,
        "Planning with a short V30 ROM requires the complete declared INFO packet");
  for (uint32_t architecture : {4u,5u,7u,8u,9u,10u}) {
   auto alternate=identity;
   alternate.architecture=architecture;
   const auto alternate_plan=plan_power_relationship_weights(rom,alternate,layout,info,requests);
   if(!has_source_range) {
    check(!alternate_plan.ok&&alternate_plan.patches.empty()&&
          alternate_plan.message.find("unqualified for this architecture")!=std::string::npos,
          "The selected INFO and short V30 ROM pairing qualifies only on Turing");
   } else {
    check(alternate_plan.ok&&alternate_plan.patches.size()==1,
          "Both A618 pairings retain 0x42 write support on other architectures");
   }
  }
  if(plan.ok) {
   auto expected_rom=rom,expected_info=info;
   word(expected_rom,relation+2,4095);word(expected_info,relation_info+weight_offset,4095);
   const auto applied=verify_power_relationship_weights(plan,identity,layout,expected_info,&expected_rom);
   const auto restored=verify_power_relationship_weights(plan,identity,layout,info,&rom,true);
   check(*plan.expected_image==expected_rom&&*plan.expected_info==expected_info&&
         applied.ok&&applied.image_verified&&restored.ok&&restored.image_verified,
         "Apply and Restore project only the selected V30 image and INFO weight word");
   check(!verify_power_relationship_weights(plan,identity,layout,expected_info,&rom).ok&&
         !verify_power_relationship_weights(plan,identity,layout,info,&expected_rom,true).ok,
         "Exact INFO with the wrong complete ROM fails Apply and Restore proof");
   auto changed_rom=expected_rom, changed_original_rom=rom;
   changed_rom[relation+4]^=1;
   changed_original_rom[relation+4]^=1;
   check(!verify_power_relationship_weights(plan,identity,layout,expected_info,&changed_rom).ok&&
         !verify_power_relationship_weights(plan,identity,layout,info,&changed_original_rom,true).ok,
         "Unselected ROM bytes remain part of both full-buffer proofs");
   auto changed_info=expected_info, changed_original=info;
   changed_info.back()^=1;
   changed_original.back()^=1;
   check(!verify_power_relationship_weights(plan,identity,layout,changed_info,&expected_rom).ok&&
         !verify_power_relationship_weights(plan,identity,layout,changed_original,&rom,true).ok,
         "Unselected INFO bytes remain part of both full-buffer proofs");
   if(layout.info_size==7724) {
    auto with_frts=rom;
    constexpr size_t dmap=0x700,cmd=dmap+0x50;
    std::fill_n(with_frts.begin()+dmap,0x7c,uint8_t{0});
    with_frts[dmap]='D';with_frts[dmap+1]='M';with_frts[dmap+2]='A';with_frts[dmap+3]='P';
    word(with_frts,dmap+4,3);word(with_frts,dmap+6,0x40);
    dword(with_frts,dmap+0x0c,0x40);dword(with_frts,dmap+0x2c,0x15);
    dword(with_frts,cmd,1);dword(with_frts,cmd+4,24);dword(with_frts,cmd+20,2);
    dword(with_frts,cmd+24,1);dword(with_frts,cmd+28,20);
    dword(with_frts,cmd+32,0x12345);dword(with_frts,cmd+36,0x100);dword(with_frts,cmd+40,2);
    auto frts_plan=plan_power_relationship_weights(with_frts,identity,layout,info,requests);
    check(frts_plan.ok,"FWSEC command outside selected power table preserves the plan");
    if(frts_plan.ok) {
     auto observed=*frts_plan.expected_image;
     dword(observed,cmd+32,0x23456);dword(observed,cmd+40,1);
     const auto accepted=verify_power_relationship_weights(frts_plan,identity,layout,*frts_plan.expected_info,&observed);
     check(accepted.ok&&accepted.image_verified&&accepted.message.find("FRTS")!=std::string::npos,
           "Only a qualified framebuffer-to-system FRTS relocation is accepted on Apply");
     auto changed_size=observed;changed_size[cmd+36]^=1;
     auto changed_unknown=observed;changed_unknown[0x800]^=1;
     auto changed_type=observed;dword(changed_type,cmd+40,3);
     check(!verify_power_relationship_weights(frts_plan,identity,layout,*frts_plan.expected_info,&changed_size).ok&&
           !verify_power_relationship_weights(frts_plan,identity,layout,*frts_plan.expected_info,&changed_unknown).ok&&
           !verify_power_relationship_weights(frts_plan,identity,layout,*frts_plan.expected_info,&changed_type).ok,
           "Changed FRTS size, unrelated image byte or unknown memory type still refuses Apply");
     auto relocated_original=with_frts;
     dword(relocated_original,cmd+32,0x23456);dword(relocated_original,cmd+40,1);
     check(!verify_power_relationship_weights(frts_plan,identity,layout,info,&relocated_original,true).ok,
           "Restore still requires the exact original FWSEC descriptor");
     // An earlier record had already moved the region: the next restart can choose another address.
     const auto moved_plan=plan_power_relationship_weights(relocated_original,identity,layout,info,requests);
     check(moved_plan.ok,"A relocated FWSEC region preserves the plan");
     if(moved_plan.ok) {
      auto again=*moved_plan.expected_image;dword(again,cmd+32,0x34567);
      auto back=again;dword(back,cmd+40,2);
      auto nowhere=again;dword(nowhere,cmd+32,0);
      const auto proves=[&](const auto& image){return verify_power_relationship_weights(moved_plan,identity,layout,*moved_plan.expected_info,&image).ok;};
      check(proves(again),"Another system-memory address is accepted");
      check(!proves(back)&&!proves(nowhere),"The framebuffer type or an empty address is not");
     }
    }
   }
  }
  check(!plan_power_relationship_weights(rom,identity,layout,info,{{1,1,{}}}).ok,
        "Opaque relation kind is inspectable but cannot produce a patch");
  for (const auto field : {4,5,6,8,12,16}) {
   auto mismatched=info;
   mismatched[target_info+field]^=1;
   check(!plan_power_relationship_weights(rom,identity,layout,mismatched,requests).ok,
         "Every selected INFO policy field must match its V30 ROM target");
  }
  if (!legacy && !has_source_range) {
   info[target_info]=0x40;
   check(!plan_power_relationship_weights(rom,identity,layout,info,requests).ok,
         "The short Turing A618 pairings require a V30 selected policy row");
  }
 }
 rom[table+9]=255;
 const auto oversized=inspect_power_weight_image(rom);
 check(oversized.ok&&!oversized.relationships_available,"Out-of-image V30 relationship extent is rejected");
}
void legacy_info_tests() {
 const PowerRelationshipLayout layout{0x20802618,5520,0x3c,0x84};
 constexpr size_t base=0x10c0, stride=0x24;
 const uint32_t policy_mask=(1u<<0)|(1u<<4)|(1u<<31);
 const uint32_t relationship_mask=(1u<<1)|(1u<<5)|(1u<<13)|(1u<<31);
 std::vector<uint8_t> info(layout.info_size);
 dword(info,4,policy_mask);
 dword(info,base-4,relationship_mask);
 const auto last_policy=layout.policy_base+31*layout.policy_stride;
 info[layout.policy_base]=0x30;
 info[last_policy]=0x30;
 dword(info,last_policy+4,11|(9u<<8)|(1u<<16));
 dword(info,last_policy+8,1000);
 dword(info,last_policy+12,123456);
 dword(info,last_policy+16,150000);
 const auto row=base+stride;
 info[row+1]=31;
 word(info,row+4,5301);
 word(info,row+6,1); // Distinct bytes at the newer layouts' weight offset.
 info[base+5*stride]=1;
 info[base+5*stride+1]=31;
 word(info,base+5*stride+4,7);
 info[base+13*stride+1]=24; // Absent from the mask.
 info[base+31*stride+1]=4; // Present, with an unrecognized row format.
 word(info,base+31*stride+4,65535);
 info.back()=0xa5;

 const auto report=decode_power_relationships(layout,info);
 check(report.available&&report.relationships.size()==4&&report.policy_mask==policy_mask&&
       report.relationship_mask==relationship_mask,"Legacy INFO honors sparse masks through the last supported index");
 if(!report.available||report.relationships.size()!=4)return;
 const auto& first=report.relationships.front();
 check(first.index==1&&first.target==31&&first.weight_raw==5301&&first.target_metadata&&
       first.target_metadata->type==11&&first.target_metadata->channel==9&&first.target_metadata->unit==1&&
       first.target_metadata->minimum==1000&&first.target_metadata->default_value==123456&&
       first.target_metadata->maximum==150000,"Legacy weight offset and target policy metadata decoded");
 check(report.relationships[1].type==1&&!report.relationships[1].weight_raw&&report.relationships[1].target_metadata&&
       !report.relationships[2].target_metadata&&report.relationships[3].index==31&&
       report.relationships[3].weight_raw==65535&&!report.relationships[3].target_metadata,
       "Unknown, absent and invalid records stay independent of valid weights");
 check(report.source_references.empty()&&report.linked_references.empty()&&report.range_references.empty()&&
       report.source_uninterpreted_policies==std::vector<uint32_t>{0,4,31},"Legacy source fields remain opaque");
 auto truncated=info;
 truncated.pop_back();
 check(!decode_power_relationships(layout,truncated).available,"Legacy INFO rejects incomplete packets");
 for(const auto invalid:{PowerRelationshipLayout{0x2080a618,5520,0x3c,0x84},
                         PowerRelationshipLayout{0x20802618,5520,0xcc,0x84},
                         PowerRelationshipLayout{0x20802618,5520,0x3c,0x88}})
  check(!decode_power_relationships(invalid,info).available,"Legacy INFO requires the exact command and policy geometry");
 const auto mismatched=power_case();
 const auto plan=plan_power_relationship_weights(mismatched.image,mismatched.identity,layout,info,{{1,1.25,5301}});
 check(!plan.ok&&plan.patches.empty()&&plan.message.find("write layout is unqualified")!=std::string::npos,
       "Legacy INFO refuses a V40 ROM even when its relationship table is valid");
}
// A sparse packet with the same selected metadata on a different, valid wire layout.
std::vector<uint8_t> single_target_packet(const PowerRelationshipLayout& layout, size_t relation_base,
                                           uint32_t index, uint8_t target, const uint8_t* policy,
                                           uint16_t weight) {
 std::vector<uint8_t> packet(layout.info_size);
 dword(packet,4,1u<<target);
 dword(packet,relation_base-4,1u<<index);
 std::copy_n(policy,20,packet.begin()+layout.policy_base+layout.policy_stride*target);
 const auto row=relation_base+0x24*index;
 packet[row+1]=target;
 word(packet,row+(layout.info_command==0x20802618?4:6),weight);
 return packet;
}

void rm26_tests() {
 const PowerRelationshipLayout layout{0x20802618,5520,0x3c,0x84};
 struct PolicyClass { uint8_t bios, runtime; };
 constexpr size_t table=0x5e00, relation_info=0x10c0, selected=5;
 for (const bool ampere : {false,true}) {
  const PowerRelationshipIdentity identity{"0000:29:00.0",ampere?7u:4u,0x4321,0x8a2b0023};
  const uint8_t header_size=ampere?0x2c:0x25, policy_stride=ampere?0x47:0x2e;
  const uint8_t relation_stride=ampere?14:10;
  const std::vector<PolicyClass> classes=ampere
      ? std::vector<PolicyClass>{{1,0},{4,3},{5,4},{16,15},{17,16}}
      : std::vector<PolicyClass>{{1,0},{4,3},{10,11}};
  const auto policy_count=static_cast<uint8_t>(classes.size());
  const auto relation_start=table+header_size+policy_stride*policy_count;
  const auto selected_rom=relation_start+relation_stride*selected;
  const auto selected_info=relation_info+0x24*selected;
  auto rom=fixture(false,0x4321);
  dword(rom,0x22c,table);
  const uint8_t header[]={0x30,header_size,policy_stride,policy_count,0,0,0,0,relation_stride,6};
  std::copy(std::begin(header),std::end(header),rom.begin()+table);
  std::vector<uint8_t> info(layout.info_size);
  dword(info,4,(1u<<policy_count)-1);
  dword(info,relation_info-4,0x21);
  for (uint32_t index=0;index<policy_count;++index) {
   const auto at=table+header_size+policy_stride*index;
   const auto row=layout.policy_base+layout.policy_stride*index;
   const uint8_t channel=static_cast<uint8_t>(6+index);
   const uint8_t unit=static_cast<uint8_t>(index%2);
   const uint32_t minimum=1000+index, rated=50000+index, maximum=70000+index;
   rom[at]=static_cast<uint8_t>((classes[index].bios&15)|(unit<<4));
   rom[at+1]=channel;
   if(ampere)rom[at+0x42]=classes[index].bios>>4;
   dword(rom,at+2,minimum);dword(rom,at+6,rated);dword(rom,at+10,maximum);
   info[row]=0x30;info[row+4]=classes[index].runtime;info[row+5]=channel;info[row+6]=unit;
   dword(info,row+8,minimum);dword(info,row+12,rated);dword(info,row+16,maximum);
  }
  rom[relation_start]=1;rom[relation_start+1]=1;word(rom,relation_start+2,6144);
  info[relation_info+1]=1;word(info,relation_info+4,6144);
  rom[selected_rom]=1;rom[selected_rom+1]=policy_count-1;word(rom,selected_rom+2,4096);
  info[selected_info+1]=policy_count-1;word(info,selected_info+4,4096);
  word(info,selected_info+6,0xbeef);
  rom[selected_rom+4]=0xa7;
  info.back()=0x5a;

  const auto image=inspect_power_weight_image(rom);
  const auto report=decode_power_relationships(layout,info);
  check(image.ok&&image.relationships_available&&image.relationships.size()==6&&
        image.relationships[selected].qualified,
        "Installed V30 layouts decode their own sparse relationship rows");
  if(image.ok&&image.relationships_available) {
   for(uint32_t index=0;index<policy_count;++index) {
    const auto& policy=image.policies[index];
    check(policy.bios_type==classes[index].bios&&policy.metadata&&
          policy.metadata->type==classes[index].runtime,"V30 class translation follows ROM policy geometry");
   }
  }
  check(report.available&&report.relationships.size()==2&&report.relationships.back().index==selected&&
        report.relationships.back().weight_raw==4096&&report.source_references.empty()&&
        report.range_references.empty()&&report.linked_references.empty()&&
        report.source_uninterpreted_policies.size()==policy_count,
        "RM26 weights use +4; unqualified source fields remain uninterpreted");
  const std::vector<PowerWeightRequest> requests={{selected,1.25,4096}};
  const auto plan=plan_power_relationship_weights(rom,identity,layout,info,requests);
  check(plan.ok&&plan.patches.size()==1&&plan.patches.front().offset==selected_rom+2,
        "Validated RM26 and the matching V30 firmware project one weight");
  if(plan.ok) {
   auto expected_rom=rom, expected_info=info;
   word(expected_rom,selected_rom+2,5120);word(expected_info,selected_info+4,5120);
   check(*plan.expected_image==expected_rom&&*plan.expected_info==expected_info&&
         verify_power_relationship_weights(plan,identity,layout,expected_info,&expected_rom).ok&&
         verify_power_relationship_weights(plan,identity,layout,info,&rom,true).ok,
         "Activation and removal check exact full RM26 INFO and V30 image bytes");
   expected_info.back()^=1;
   check(!verify_power_relationship_weights(plan,identity,layout,expected_info).ok,
         "An unselected RM26 byte invalidates proof");
   PowerRelationshipLayout alternate_wire=layout;
   alternate_wire.info_command=0x2080a618;
   check(!verify_power_relationship_weights(plan,identity,alternate_wire,*plan.expected_info).ok,
         "A changed INFO routing command invalidates proof");
  }
  auto wrong_identity=identity;
  wrong_identity.architecture=ampere?4:7;
  check(!plan_power_relationship_weights(rom,wrong_identity,layout,info,requests).ok,
        "The exact architecture and ROM/INFO combination is required for a write");
  const auto target=layout.policy_base+layout.policy_stride*(policy_count-1);
  const struct {
   PowerRelationshipLayout layout;
   size_t relation_base, weight_offset;
  } alternate_layouts[] = {
   {{0x20802618,5392,0x3c,0x80},0x1040,4},
   {{0x2080a618,7724,0x58,0xc8},0x195c,6},
   {{0x2080a618,8620,0x58,0xe4},0x1cdc,6},
   {{0x2080a618,8632,0x58,0xe4},0x1cdc,6},
  };
  for(const auto& alternate : alternate_layouts) {
   const auto& wire=alternate.layout;
   const auto row=alternate.relation_base+0x24*selected;
   const auto wire_target=wire.policy_base+wire.policy_stride*(policy_count-1);
   auto packet=single_target_packet(wire,alternate.relation_base,selected,policy_count-1,
                                    info.data()+target,4096);
   word(packet,row+(alternate.weight_offset==6?4:6),0xa55a);
   packet.back()=0x5a;
   if(wire.info_size==8632) {
    dword(packet,0x21ac,1u<<2);
    dword(packet,0x21b0,1u<<6);
    dword(packet,0x21b4,1u<<11);
   }
   const auto alternate_plan=plan_power_relationship_weights(rom,identity,wire,packet,requests);
   check(alternate_plan.ok==(ampere||wire.info_command==layout.info_command),
         "Alternate INFO geometry requires its matching V30 ROM");
   if(!alternate_plan.ok) continue;
   auto expected_rom=rom, expected_info=packet;
   word(expected_rom,selected_rom+2,5120);
   word(expected_info,row+alternate.weight_offset,5120);
   check(alternate_plan.patches.size()==1 && alternate_plan.patches.front().offset==selected_rom+2 &&
         *alternate_plan.expected_image==expected_rom && *alternate_plan.expected_info==expected_info,
         "Alternate INFO edits preserve every byte outside the selected weight");
   check(verify_power_relationship_weights(alternate_plan,identity,wire,expected_info,&expected_rom).ok &&
         verify_power_relationship_weights(alternate_plan,identity,wire,packet,&rom,true).ok,
         "Apply and Restore require both exact buffers on alternate INFO layouts");
   expected_info.back()^=1;
   check(!verify_power_relationship_weights(alternate_plan,identity,wire,expected_info).ok,
         "Unexpected trailing bytes invalidate activation evidence");
   for(const auto field : {0,4,5,6,8,12,16}) {
    auto changed=packet;
    changed[wire_target+field]^=field==0?0x70:1;
    check(!plan_power_relationship_weights(rom,identity,wire,changed,requests).ok,
          "Alternate INFO writes require a V30 target and all paired policy fields");
   }
   check(!plan_power_relationship_weights(rom,wrong_identity,wire,packet,requests).ok,
         "The alternate INFO layout alone cannot qualify a different architecture");
  }
  for (const auto& a618 : {PowerRelationshipLayout{},PowerRelationshipLayout{0x2080a618,20000,0xcc,0xfc}}) {
   const auto packet=single_target_packet(a618,a618.info_size==20000?0x3fd0:0x41d0,selected,
                                          policy_count-1,info.data()+target,4096);
   const auto decoded=decode_power_relationships(a618,packet);
   check(decoded.available && decoded.relationships.size()==1 && decoded.relationships[0].target_metadata &&
         decoded.relationships[0].weight_raw==4096,"Alternate A618 wire fixture decodes independently");
   const auto mismatch=plan_power_relationship_weights(rom,identity,a618,packet,requests);
   check(!mismatch.ok && mismatch.patches.empty() && mismatch.message.find("write layout is unqualified")!=std::string::npos,
         "Matching weight and target metadata cannot qualify an A618 packet for RM26-only firmware");
  }
  const PowerRelationshipLayout compact_rm26{0x20802618,5008,0x34,0x74};
  const auto compact_packet=single_target_packet(compact_rm26,0x0eb8,selected,
                                                 policy_count-1,info.data()+target,4096);
  check(decode_power_relationships(compact_rm26,compact_packet).available &&
        !plan_power_relationship_weights(rom,identity,compact_rm26,compact_packet,requests).ok,
        "Compact RM26 permits inspection on other architectures and qualifies writes on Turing only");
  auto wrong_info=info;
  wrong_info[target]=0x40;
  check(!plan_power_relationship_weights(rom,identity,layout,wrong_info,requests).ok,
        "A non-V30 RM26 target row cannot qualify a weight");
  // Change one decoded field at a time, keeping the other target metadata valid.
  for (const auto field : {4,5,6,8,12,16}) {
   wrong_info=info;
   wrong_info[target+field]^=1;
   check(!plan_power_relationship_weights(rom,identity,layout,wrong_info,requests).ok,
         "RM26 requires agreement on type, channel, unit and each of the three limits");
  }
  auto wrong_rom=rom;
  const auto target_rom=table+header_size+policy_stride*(policy_count-1);
  wrong_rom[target_rom]^=2;
  check(!plan_power_relationship_weights(wrong_rom,identity,layout,info,requests).ok,
        "Unknown V30 classes remain outside the typed relationship contract");
  wrong_rom=rom;
  ++wrong_rom[table+8];
  check(!inspect_power_weight_image(wrong_rom).relationships_available,
        "The exact V30 relationship row stride is required");
 }
}
void read_only_table_tests() {
 for (const auto& shape : {std::pair<uint8_t,uint8_t>{0x32,0x53},{0x34,0x5b},{0x2c,0x4b}}) {
  constexpr size_t table=0x400;
  auto rom=fixture();
  dword(rom,0x22c,table);
  const auto [header,stride]=shape;
  rom[table]=0x30; rom[table+1]=header; rom[table+2]=stride; rom[table+3]=2;
  rom[table+8]=14; rom[table+9]=1;
  rom[table+header]=1;
  rom[table+header+stride]=4; // Known on some V30 tables only.
  const auto inspection=inspect_power_weight_image(rom);
  check(inspection.ok && inspection.policies.size()==2 && inspection.policies[0].metadata &&
        !inspection.policies[1].metadata && !inspection.relationships_available,
        "Legacy policy-only tables retain their own translations and expose no weight rows");
 }
 auto c=power_case();
 constexpr size_t target=object_vfe+0x38+9*0x66;
 c.image[target]=4;
 c.info[0xcc+9*0x104+4]=27;
 const auto inspection=inspect_power_weight_image(c.image);
 check(inspection.relationships_available && inspection.policies[9].metadata &&
       inspection.policies[9].metadata->type==27 && !inspection.relationships[0].qualified &&
       !plan_power_relationship_weights(c.image,c.identity,{},c.info,{{0,1.25,4096}}).ok,
       "A translated inspection-only V40 class stays read-only even with matching INFO");
}

std::vector<uint8_t> gm204_policy_fixture(uint16_t device=0x13c0) {
 constexpr size_t table=0x5d00, header=0x1f, stride=0x2e, count=15;
 auto rom=fixture(false,device);
 dword(rom,0x22c,table);
 std::fill_n(rom.begin()+table,header+stride*count,uint8_t{0});
 rom[table]=0x30;rom[table+1]=header;rom[table+2]=stride;rom[table+3]=count;
 const auto unknown=table+header;
 rom[unknown]=2;rom[unknown+1]=5;
 dword(rom,unknown+2,25000);dword(rom,unknown+6,250000);dword(rom,unknown+10,250000);
 const auto board=table+header+stride*5;
 rom[board]=0x21; // Class 1 with an unrelated high flag; unit bit 4 is clear.
 rom[board+1]=3;
 dword(rom,board+2,120000);dword(rom,board+6,263200);dword(rom,board+10,330000);
 return rom;
}

void gp102_policy_inspection_test() {
 auto rom=fixture(false,0x1b02);
 constexpr size_t table=0x5000, row=table+0x26+2*0x36;
 dword(rom,0x22c,table);
 std::fill_n(rom.begin()+table,0x26+20*0x36,uint8_t{0});
 rom[table]=0x30;rom[table+1]=0x26;rom[table+2]=0x36;rom[table+3]=20;
 rom[table+0x0a]=2;rom[table+0x1f]=15;rom[table+0x20]=14;
 rom[table+0x26+15*0x36]=10;rom[table+0x26+14*0x36]=10;
 const size_t rail=table+0x26+3*0x36;
 rom[rail]=4;rom[rail+1]=3;
 dword(rom,rail+2,1000);dword(rom,rail+6,66000);dword(rom,rail+10,78000);
 rom[table+0x26+11*0x36]=8;
 rom[row]=0x21;
 dword(rom,row+2,125000);dword(rom,row+6,250000);dword(rom,row+10,300000);
 const size_t threshold=table+0x26+7*0x36;
 rom[threshold]=0x15;rom[threshold+1]=4;
 dword(rom,threshold+2,1000);dword(rom,threshold+6,14000);dword(rom,threshold+10,17000);
 rom[table+8]=10;rom[table+9]=3;
 const size_t relations=table+0x26+20*0x36;
 rom[relations]=1;rom[relations+1]=2;word(rom,relations+2,4096);
 rom[relations+10]=2;rom[relations+11]=3;word(rom,relations+12,0x7d05);
 const auto parsed=inspect_power_weight_image(rom,0x1b02);
 check(parsed.ok && parsed.policies.size()==20 && parsed.policies[2].metadata &&
       parsed.policies[2].metadata->minimum==125000 && parsed.policies[2].metadata->default_value==250000 &&
       parsed.policies[2].metadata->maximum==300000 && !parsed.policies[2].qualified &&
       parsed.relationships_available && parsed.relationships.size()==3 &&
       parsed.relationships[0].weight_raw==4096 && !parsed.relationships[0].qualified &&
       !parsed.relationships[1].weight_raw && !parsed.relationships[2].weight_raw,
       "GP102 board bounds and type-1 weights are inspection-only; other payloads remain opaque");
 if (parsed.ok && parsed.policies.size()==20) {
  check(parsed.policies[2].header_roles==std::vector<std::string>{"Total graphics power"} &&
        parsed.policies[14].header_roles==std::vector<std::string>{"Power target floor"} &&
        parsed.policies[15].header_roles==std::vector<std::string>{"Power target"} &&
        parsed.policies[15].metadata && parsed.policies[15].metadata->type==11 && !parsed.policies[15].qualified,
        "GP102 header selectors and class-10 runtime type are inspection-only");
  const auto& rail_policy=parsed.policies[3];
  const auto& zero_policy=parsed.policies[11];
  check(rail_policy.metadata && rail_policy.metadata->type==3 && rail_policy.metadata->channel==3 &&
        rail_policy.metadata->minimum==1000 && rail_policy.metadata->default_value==66000 &&
        rail_policy.metadata->maximum==78000 && !rail_policy.qualified,
        "GP102 class-4 common limits and driver class are inspection-only");
  check(zero_policy.metadata && zero_policy.metadata->type==9 && zero_policy.metadata->maximum==0 &&
        !zero_policy.qualified, "GP102 class-8 zero limits are retained for inspection");
  rom[table+0x1f]=14;
  const auto shared=inspect_power_weight_image(rom,0x1b02);
  check(shared.ok && shared.policies[14].header_roles==std::vector<std::string>{"Power target","Power target floor"},
        "Multiple header selectors can reference the same policy");
  rom[table+0x0a]=19;rom[table+0x1f]=0xff;rom[table+0x20]=20;
  const auto missing=inspect_power_weight_image(rom,0x1b02);
  check(missing.ok && std::none_of(missing.policies.begin(),missing.policies.end(),
        [](const auto& p){return !p.header_roles.empty();}),"Empty, absent and out-of-range selectors assign no role");
  const auto& r=parsed.policies[7];
  check(!r.qualified && r.metadata && r.metadata->type==4 && r.metadata->channel==4 &&
        r.metadata->unit==1 && r.metadata->minimum==1000 && r.metadata->default_value==14000 &&
        r.metadata->maximum==17000, "GP102 class-5 hardware thresholds match driver metadata for inspection");
 }
}

void gm204_policy_inspection_tests() {
 constexpr size_t table=0x5d00, header=0x1f, stride=0x2e, count=15;
 auto rom=gm204_policy_fixture();
 const auto original=rom;
 const auto inspected=inspect_power_weight_image(rom,0x13c0);
 check(inspected.ok && inspected.table_offset==table && inspected.table_version==0x30 &&
       inspected.header_size==header && inspected.stride==stride && inspected.count==count &&
       inspected.table_size==header+stride*count && rom==original,
       "Synthetic GM204 table is inspected at its exact V30 shape without changing the image");
 check(inspected.ok && !inspected.relationships_available && inspected.relationships.empty(),
       "GM204 policy inspection does not invent firmware relationship weights");
 if (!inspected.ok || inspected.policies.size()!=count) return;
 const auto& board=inspected.policies[5];
 check(board.index==5 && board.bios_type==1 && board.metadata &&
       board.metadata->policy==5 && board.metadata->type==0 && board.metadata->channel==3 &&
       board.metadata->unit==0 && board.metadata->minimum==120000 &&
       board.metadata->default_value==263200 && board.metadata->maximum==330000 &&
       !board.qualified,
       "GM204 class-1 board row exposes its mW bounds for read-only inspection");
 check(inspected.policies[0].bios_type==2 && !inspected.policies[0].metadata &&
       !inspected.policies[0].qualified,
       "An unknown GM204 class is retained without an invented translation");

 const PowerRelationshipIdentity identity{"0000:29:00.0",4,0x13c0,0};
 const PowerRelationshipLayout layout{0x20802618,5520,0x3c,0x84};
 std::vector<uint8_t> info(layout.info_size);
 dword(info,4,1u<<5);dword(info,0x10bc,1);
 const auto target=layout.policy_base+5*layout.policy_stride;
 info[target]=0x30;info[target+5]=3;
 dword(info,target+8,120000);dword(info,target+12,263200);dword(info,target+16,330000);
 info[0x10c1]=5;word(info,0x10c4,4096);
 check(decode_power_relationships(layout,info).available,
       "The fabricated matching RM26 packet is independently decodable");
 const auto plan=plan_power_relationship_weights(rom,identity,layout,info,{{0,1.25,4096}});
 check(!plan.ok && plan.patches.empty(),
       "Matching synthetic INFO cannot turn GM204 policy inspection into a weight write");

 auto changed=rom;
 changed[table+5*stride+header]=0x31;
 const auto current=inspect_power_weight_image(changed,0x13c0);
 check(current.ok && current.policies[5].metadata && current.policies[5].metadata->unit==1 &&
       !current.policies[5].qualified,
       "Only V30 row bit 4 changes the inspected unit from mW to mA");
 for (const auto [field,value] : {std::pair<size_t,uint8_t>{0,0x40},{1,0x20},{2,0x2f}}) {
  changed=rom;changed[table+field]=value;
  check(!inspect_power_weight_image(changed,0x13c0).ok,
        "GM204 inspection requires the exact version, header and stride");
 }
 changed=rom;changed[table+3]=0;
 check(!inspect_power_weight_image(changed,0x13c0).ok,
       "An empty GM204 policy table is rejected");

 check(!inspect_power_weight_image(rom,0x13c1).ok &&
       inspect_power_weight_image(gm204_policy_fixture(0x4318),0x4318).ok,
       "GM204 inspection pairs the supplied PCI ID without a board allowlist");
 changed=rom;dword(changed,0x22c,0x5f00);
 std::copy_n(rom.begin()+table,4,changed.begin()+0x5f00);
 check(!inspect_power_weight_image(changed,0x13c0).ok,
       "A GM204 table whose declared rows cross the legacy image is rejected");
 changed=rom;changed.resize(0x7000);
 image(changed,0x6000,0x1000,0xe0,0x13c0);
 std::copy_n(rom.begin()+table,header+stride*count,changed.begin()+0x6200);
 dword(changed,0x22c,0x6200);
 check(!inspect_power_weight_image(changed,0x13c0).ok,
       "A GM204-shaped table in an adjacent nonlegacy image has the wrong owner");
}

void modern_pairing_tests() {
 const auto c=power_case();
 for (const auto& layout : {PowerRelationshipLayout{0x2080a618,20000,0xcc,0xfc},
                            PowerRelationshipLayout{0x20802618,5520,0x3c,0x84}}) {
  const bool compact=layout.info_size==20000;
  const size_t base=compact?0x3fd0:0x10c0;
  auto packet=single_target_packet(layout,base,0,9,c.info.data()+0xcc+9*0x104,4096);
  packet[layout.policy_base+9*layout.policy_stride]=0x30; // Understood on both wires.
  const auto decoded=decode_power_relationships(layout,packet);
  check(decoded.available && decoded.relationships.size()==1 && decoded.relationships[0].target_metadata,
        "V40 pairing fixture has an independently valid target");
  const auto plan=plan_power_relationship_weights(c.image,c.identity,layout,packet,{{0,1.25,4096}});
  check(plan.ok==compact,"V40 weights qualify on compact A618 and refuse matched RM26");
 }
 auto rom=c.image;
 rom[0x10b]^=1;
 check(!inspect_power_weight_image(rom).ok,"Power inspection enforces the BIT checksum");
 rom=c.image;
 dword(rom,0x2210+120,0x14);
 check(!inspect_power_weight_image(rom).ok,"Power inspection requires the power object as owner");
 rom=c.image;
 word(rom,0x1086,0xabcd);
 check(!inspect_power_weight_image(rom).ok,"Power inspection validates the adjacent EFI identity");
}

void individual_policy_readbacks() {
 auto test=power_case();
 const PowerRelationshipLayout layout{};
 dword(test.info,0x41cc,0); // An adapter can expose policy definitions with no weighted edges.
 auto image=inspect_power_weight_image(test.image,test.identity.device_id);
 auto read=[&]{ return decode_power_relationships(layout,test.info); };
 const auto& current=image.policies.at(9);
 auto live=read();
 check(live.available && live.relationships.empty() && live.policies[9] &&
       std::string(firmware_power_policy_evidence(current,live))=="Matches driver definition",
       "Policy-only INFO independently corroborates the BIOS current row");
 const auto at=layout.policy_base+9*layout.policy_stride;
 test.info[at+6]=0;
 check(std::string(firmware_power_policy_evidence(current,read()))=="Driver binding differs",
       "A watt row cannot confirm a firmware current definition with the same bounds");
 test.info[at+6]=1;
 dword(test.info,at+16,81000);
 auto changed=read();
 check(std::string(firmware_power_policy_evidence(current,changed))=="Driver bounds differ" &&
       std::string(firmware_power_policy_evidence(image.policies[2],changed))=="Matches driver definition",
       "Changed driver ceiling leaves an independently matched sibling available");
 test.info[at+6]=3;
 check(std::string(firmware_power_policy_evidence(current,read()))=="Unknown driver row",
       "Unknown live units do not corroborate a BIOS row");
 dword(test.info,4,1u<<2);
 check(std::string(firmware_power_policy_evidence(current,read()))=="Absent from driver" &&
       std::string(firmware_power_policy_evidence(current,{}))=="BIOS only",
       "An absent policy and a missing live packet remain distinct");
 auto foreign=test.identity;
 foreign.device_id^=1;
 auto qualified=power_case();
 check(!inspect_power_weight_image(qualified.image,foreign.device_id).ok &&
       !plan_power_relationship_weights(qualified.image,foreign,layout,qualified.info,{{0,1.25,4096}}).ok,
       "Another PCI device's complete image cannot qualify a relationship preview");
 for (const PowerRelationshipLayout partial : {PowerRelationshipLayout{0x2080a618,5392,60,128},
                                               PowerRelationshipLayout{0x2080a618,8236,88,216}}) {
  std::vector<uint8_t> packet(partial.info_size);
  dword(packet,4,1u<<9);
  const auto base=partial.policy_base+9*partial.policy_stride;
  packet[base]=0x30; packet[base+4]=30; packet[base+5]=9; packet[base+6]=1;
  dword(packet,base+8,1); dword(packet,base+12,45000); dword(packet,base+16,45000);
  const auto policy_only=decode_power_relationships(partial,packet);
  check(policy_only.policies_available && !policy_only.available && policy_only.relationships.empty() &&
        std::string(firmware_power_policy_evidence(current,policy_only))=="Matches driver definition" &&
        !plan_power_relationship_weights(test.image,test.identity,partial,packet,{{0,1.25,4096}}).ok,
        "A cataloged INFO header can corroborate definitions without interpreting the relationship tail");
 }
}
void older_relationship_rows() {
 const auto test = power_case();
 const PowerRelationshipLayout layouts[] = {{0x20802618,5392,0x3c,0x80}, {0x2080a618,7724,0x58,0xc8},
                                            {0x2080a618,8620,0x58,0xe4}};
 const size_t bases[] = {0x1040, 0x195c, 0x1cdc};
 const size_t weights[] = {4, 6, 6};
 for (size_t n = 0; n < 3; ++n) {
  const auto& layout = layouts[n];
  const auto base = bases[n];
  std::vector<uint8_t> info(layout.info_size);
  dword(info,4,1u<<9);
  const auto target = layout.policy_base + 9 * layout.policy_stride;
  info[target]=0x30;info[target+4]=30;info[target+5]=9;info[target+6]=1;
  dword(info,target+8,1);dword(info,target+12,45000);dword(info,target+16,45000);
  dword(info,base-4,1u<<1);
  const auto row = base + 0x24;
  info[row+1]=9;word(info,row+weights[n],4096);
  const auto report=decode_power_relationships(layout,info);
  check(report.available && report.relationships.size()==1 && report.relationships[0].target==9 &&
        report.relationships[0].weight_raw==4096 && report.relationships[0].target_metadata &&
        report.source_uninterpreted_policies==std::vector<uint32_t>{9},
        "Older relationship rows report exact target and weight without guessing source fields");
  check(!plan_power_relationship_weights(test.image,test.identity,layout,info,{{1,1.25,4096}}).ok,
        "A readable relationship row alone does not qualify a firmware write");
 }
}
void extended_relationship_info() {
 const PowerRelationshipLayout layout{0x2080a618,8632,0x58,0xe4};
 constexpr size_t base=0x1cdc, first_weight=base+6, last_weight=base+31*0x24+6;
 // The captured short A618 transport has V40 targets and the same +6 Q4.12
 // words as the longer A618 transport. Source fields are separately unknown.
 for(const auto header:{uint8_t{0x38},uint8_t{0x3d}}) {
  auto test=power_case(header);
  for(const uint32_t architecture:{7u,9u,10u}) {
   auto identity=test.identity;identity.architecture=architecture;
   std::vector<uint8_t> info(layout.info_size,0);
   dword(info,4,(1u<<2)|(1u<<9));dword(info,base-4,(1u<<0)|(1u<<31));
   for(const auto target:{2u,9u}) {
    const auto policy=layout.policy_base+target*layout.policy_stride;
    std::copy_n(test.info.begin()+0xcc+target*0x104,20,info.begin()+policy);
    info[policy]=0x40;
    info[policy+0x80]=0xb7; // Uninterpreted source-policy bytes.
   }
   info[base+1]=9;word(info,base+4,0x1234);word(info,first_weight,4096);
   const auto row=base+31*0x24;
   info[row+1]=2;word(info,row+4,0xa55a);word(info,last_weight,6144);
   dword(info,0x21ac,1u<<2);dword(info,0x21b0,1u<<6);dword(info,0x21b4,1u<<11);
   const auto report=decode_power_relationships(layout,info);
   check(report.available&&report.relationships.size()==2&&report.relationships.back().index==31&&
         report.relationships[0].weight_raw==4096&&report.relationships[1].weight_raw==6144&&
         report.relationships[1].target_metadata&&report.source_references.empty()&&
         report.range_references.empty()&&report.linked_references.empty()&&
         report.source_uninterpreted_policies==std::vector<uint32_t>({2,9}),
         "Short A618 V40 targets decode weights and leave source fields uninterpreted");
   const std::vector<PowerWeightRequest> requests={{0,4097.0/4096,4096},{31,1.25,6144}};
   const auto plan=plan_power_relationship_weights(test.image,identity,layout,info,requests);
   check(plan.ok&&plan.patches.size()==2,"V40 short A618 qualifies by firmware/packet binding across identities");
   if(!plan.ok)continue;
   auto expected_info=info,expected_image=test.image;
   word(expected_info,first_weight,4097);word(expected_info,last_weight,5120);
   const auto image=inspect_power_weight_image(test.image);
   word(expected_image,image.relationships[0].offset+2,4097);
   word(expected_image,image.relationships[31].offset+2,5120);
   check(*plan.expected_info==expected_info&&*plan.expected_image==expected_image,
         "Only selected +6 INFO words and +2 firmware words change on short A618 V40");
   check(verify_power_relationship_weights(plan,identity,layout,expected_info,&expected_image).ok&&
         verify_power_relationship_weights(plan,identity,layout,info,&test.image,true).ok,
         "Short A618 V40 apply and removal require complete exact INFO and ROM bytes");
   for(const auto offset:{base+4,size_t{layout.policy_base+9*layout.policy_stride+0x80},size_t{0x21ac},size_t{0x21b0},size_t{0x21b4}}) {
    auto changed=expected_info;changed[offset]^=1;
    check(!verify_power_relationship_weights(plan,identity,layout,changed,&expected_image).ok,
          "Unselected INFO words, source fields and appended masks must remain exact");
   }
   for(const auto field:{0,4,5,6,8,12,16}) {
    auto changed=info;changed[layout.policy_base+9*layout.policy_stride+field]^=field==0?0x70:1;
    check(!plan_power_relationship_weights(test.image,identity,layout,changed,requests).ok,
          "V40 short A618 rejects wrong row version, type, channel, unit or policy limits");
   }
   auto mixed=info;mixed[layout.policy_base+9*layout.policy_stride]=0x30;
   check(!plan_power_relationship_weights(test.image,identity,layout,mixed,requests).ok,
         "A selected V30 INFO target cannot qualify the short V40 firmware pairing");
   auto wrong=layout;wrong.policy_stride-=4;
   check(!plan_power_relationship_weights(test.image,identity,wrong,info,requests).ok,
         "The V40 table does not qualify an unknown short INFO geometry");
  }
 }
}
void power_tests(){PowerRelationshipLayout layout;
 for(const auto header:{uint8_t{0x38},uint8_t{0x3d}}){auto c=power_case(header);const auto original=c.image,info=c.info;const auto image=inspect_power_weight_image(c.image);const auto report=decode_power_relationships(layout,c.info);
  check(image.ok&&image.relationships_available&&image.header_size==header&&image.selector_version==0x12345678&&image.selector_oem==0x9a,"Both released V40 headers and current ROM ownership/selector parsed");
  check(image.relationships[0].qualified&&image.relationships[0].kind==1&&image.policies[9].metadata->type==30&&image.policies[9].metadata->unit==1,"BIOS class translation and unit flag only bit0, unknown flags preserved");
  check(report.available&&report.relationships.size()==2&&report.relationships[0].weight_raw==4096&&report.relationships[1].weight_raw==6144,"INFO sparse alternate target indices decoded independently");
  check(report.linked_references.size()==1&&report.linked_references[0].available&&report.linked_references[0].relationship==31&&report.range_references[0].available,"Configured type32 links and type33 ranges decoded");
  const auto source=std::find_if(report.source_references.begin(),report.source_references.end(),[](const auto& r){return r.policy==0;});check(source!=report.source_references.end()&&source->available&&source->enabled==true&&source->relationships==std::vector<uint32_t>{0},"Configured type0 enabled reference range decoded");
  auto plan=plan_power_relationship_weights(c.image,c.identity,layout,c.info,{{0,1.25,4096},{31,0,6144}});check(plan.ok&&plan.patches.size()==2&&plan.selected.size()==2,"Whole selected image and INFO matching produces two typed weight spans");
  check(c.image==original&&c.info==info,"Pure planning never modifies input evidence");
  if(!plan.ok)continue;check(plan.patches[0].offset==image.relationships[0].offset+2&&plan.patches[0].before.size()==2&&plan.patches[0].after.size()==2,"Selected projection is exact little-endian H span");
  std::set<uint32_t> allowed;for(const auto& p:plan.patches){allowed.insert(p.offset);allowed.insert(p.offset+1);}bool preserved=true;for(uint32_t i=0;i<original.size();++i)if(original[i]!=(*plan.expected_image)[i]&&!allowed.count(i))preserved=false;check(preserved,"Only selected weights differ; checksum/object/unknown bytes are not repaired");
  check(verify_power_relationship_weights(plan,c.identity,layout,*plan.expected_info,plan.expected_image.get()).ok,"Exact expected image and full INFO verify");
  check(verify_power_relationship_weights(plan,c.identity,layout,c.info,&c.image,true).ok,"Original full INFO and image verify for explicit removal proof");
  auto changed=*plan.expected_info;changed[0x5000]^=1;check(!verify_power_relationship_weights(plan,c.identity,layout,changed).ok,"Unselected unknown INFO change invalidates activation proof");
   auto changed_image=*plan.expected_image;changed_image[0x700]^=1;
   const auto mismatch=verify_power_relationship_weights(plan,c.identity,layout,*plan.expected_info,&changed_image);
   check(!mismatch.ok&&mismatch.message.find("1 byte(s); first offset 0x700")!=std::string::npos,
         "Complete image verification reports the first unselected difference");
  auto other=c.identity;other.subsystem_id^=1;check(!verify_power_relationship_weights(plan,other,layout,*plan.expected_info).ok,"Changed adapter identity refused");
  auto forged=plan;forged.patches.clear();forged.selected[0].after_raw=0;check(verify_power_relationship_weights(forged,c.identity,layout,*plan.expected_info,plan.expected_image.get()).ok,"Public review projection cannot forge authoritative plan");
 }
 auto c=power_case();auto changed=c.info;changed[0x41d0+31*0x24]=7;auto report=decode_power_relationships(layout,changed);check(report.available&&!report.relationships[1].weight_raw&&report.relationships[1].target_metadata.has_value(),"Unknown relationship kinds retain target inspection but not weights");
 check(plan_power_relationship_weights(c.image,c.identity,layout,changed,{{0,1.5,{}}}).ok,"Unrelated unknown relationship does not remove a qualified selection");
 changed=c.info;dword(changed,0xcc+9*0x104+4,30|(9u<<8)|(8u<<16));report=decode_power_relationships(layout,changed);check(report.available&&!report.relationships[0].target_metadata&&report.relationships[1].target_metadata.has_value(),"Unknown target units independent from unrelated valid targets");
 check(!plan_power_relationship_weights(c.image,c.identity,layout,changed,{{0,1.5,{}}}).ok,"Selected unknown target unit refuses projection");
 changed=c.info;word(changed,0xcc+3*0x104+0x34,0xffff);word(changed,0xcc+3*0x104+0x36,0);report=decode_power_relationships(layout,changed);check(report.range_references[0].available&&report.range_references[0].relationships.empty(),"Reversed type33 range is empty valid, not a sentinel");
 changed=c.info;word(changed,0xcc+0xbc,1);word(changed,0xcc+0xbe,0);report=decode_power_relationships(layout,changed);check(!report.source_references[0].available,"Enabled reversed type0 range remains invalid");
 changed=c.info;changed[0xcc+0xb9]=2;report=decode_power_relationships(layout,changed);check(!report.source_references[0].available&&!report.source_references[0].enabled,"Unknown type0 flag does not invent enable state");
 changed=c.info;changed.resize(20511);check(!decode_power_relationships(layout,changed).available,"Truncated INFO rejected");auto wrong_layout=layout;wrong_layout.policy_stride=0x100;check(!decode_power_relationships(wrong_layout,c.info).available,"Only sourced INFO geometry accepted");
 check(!plan_power_relationship_weights(c.image,c.identity,layout,c.info,{{0,1,{}},{0,2,{}}}).ok,"Duplicate selected relationships rejected before projection");check(!plan_power_relationship_weights(c.image,c.identity,layout,c.info,{{32,1,{}}}).ok,"Out-of-capacity selection rejected");
 check(!plan_power_relationship_weights(c.image,c.identity,layout,c.info,{{0,1,4000}}).ok,"Stale expected raw weight rejected");changed=c.info;dword(changed,0xcc+9*0x104+12,44000);check(!plan_power_relationship_weights(c.image,c.identity,layout,changed,{{0,1,{}}}).ok,"All target limits must match image exactly");
 auto short_image=c.image;short_image.resize(object_vfe+0x38+32*0x66+10);check(!inspect_power_weight_image(short_image).relationships_available,"Truncated relationship extent is not writable");
 for(const auto multiplier:{-1.0,16.0,0.1,std::numeric_limits<double>::infinity(),std::numeric_limits<double>::quiet_NaN()}){bool refused=false;try{power_weight_raw(multiplier);}catch(const std::exception&){refused=true;}check(refused,"Nonfinite/out-of-range/inexact Q4.12 refused");}
 check(power_weight_raw(0)==0&&power_weight_raw(65535.0/4096)==65535&&power_weight_raw(1)==4096,"Q4.12 endpoints and unity exact");
 c.identity.architecture=10;c.identity.device_id=0x1234;c.identity.subsystem_id=0x76543210;c.identity.slot="0000:7b:01.1";for(const auto at:{0x86u,0x1086u,0x2706u,0x3086u})word(c.image,at,0x1234);dword(c.image,0x220c,0x1234);check(plan_power_relationship_weights(c.image,c.identity,layout,c.info,{{0,1,{}}}).ok,"Alternate current architecture/identity not selected by board or driver lists");
}
}
int main(){gp102_policy_inspection_test();power_tests();short_v30_tests();legacy_info_tests();rm26_tests();read_only_table_tests();gm204_policy_inspection_tests();modern_pairing_tests();individual_policy_readbacks();older_relationship_rows();extended_relationship_info();std::printf("Power relationships: %d checks, %d failures\n",checks,failures);return failures?1:0;}
