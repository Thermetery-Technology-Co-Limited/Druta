// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "../power_weight_capture.h"
#include <algorithm>
#include <cstring>

namespace druta::ui::test {
inline std::vector<uint8_t> maxwell_power_receipt_image() {
 std::vector<uint8_t> image(4096,0);
 const auto u16=[&](size_t at,uint16_t value) {
  image.at(at)=static_cast<uint8_t>(value);
  image.at(at+1)=static_cast<uint8_t>(value>>8);
 };
 const auto u32=[&](size_t at,uint32_t value) {
  u16(at,static_cast<uint16_t>(value));u16(at+2,static_cast<uint16_t>(value>>16));
 };
 image[0]=0x55;image[1]=0xaa;u16(24,0x80);
 std::copy_n("PCIR",4,image.begin()+0x80);
 u16(0x86,0x13c0);u16(0x8a,24);u16(0x90,8);
 std::copy_n("BIT",3,image.begin()+0x102);
 image[0x100]=0xff;image[0x101]=0xb8;image[0x108]=12;image[0x109]=6;image[0x10a]=2;
 for(size_t at=0x100;at<0x10b;++at)image[0x10b]-=image[at];
 image[0x10c]='P';image[0x10d]=2;u16(0x10e,0x30);u16(0x110,0x180);
 image[0x112]='i';image[0x113]=2;u16(0x114,5);u16(0x116,0x1d0);
 u32(0x1d0,0x12345678);image[0x1d4]=0x5a;u32(0x1ac,0x300);
 image[0x300]=0x30;image[0x301]=0x1f;image[0x302]=0x2e;image[0x303]=6;
 constexpr size_t board=0x300+0x1f+5*0x2e;
 image[board]=1;image[board+1]=3;
 u32(board+2,120000);u32(board+6,263200);u32(board+10,330000);
 unsigned sum=0;for(auto byte:image)sum+=byte;
 image[0x200]=static_cast<uint8_t>(0u-sum);
 return image;
}

inline PowerWeightCapture maxwell_power_receipt_capture() {
 PowerWeightCapture capture;
 capture.image=maxwell_power_receipt_image();
 capture.image_availability=capture.registry_availability=VoltagePolicyAvailability::available;
 capture.identity={"0000:29:00.0",3,0x13c0,0x87654321};
 auto& adapter=capture.adapter;
 adapter.size=sizeof(adapter);
 std::strcpy(adapter.slot,"0000:29:00.0");
 std::strcpy(adapter.uuid,"GPU-maxwell-receipt-test");
 adapter.nvapi_ok=adapter.nvapi_selected=1;
 adapter.nvapi_handle=42;
 adapter.nvapi_devid=0x13c0;adapter.nvapi_subsys=0x87654321;
 auto& target=capture.target;
 target.size=sizeof(target);
 std::strcpy(target.slot,"0000:29:00.0");
 target.handle=adapter.nvapi_handle;
 target.architecture=3;target.device_id=0x13c0;target.subsystem_id=0x87654321;
 capture.windows=VoltageScaffoldWindowsTarget{"0000:29:00.0",
  "PCI\\VEN_10DE&DEV_13C0&SUBSYS_87654321\\MAXWELL",
  "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\0007"};
 capture.registry=PowerWeightRegistrySnapshot{{L"EnableGpuFirmware",4,{0x11,0,0,0}}};
 return capture;
}
} // namespace druta::ui::test
