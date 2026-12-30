// SPDX-License-Identifier: GPL-3.0-or-later

// Which device the firmware in the root is for: what sysctl and the framebuffer report.
// fwprep writes it beside the IOKit registry (/System/Library/Caches/idroid/identity, lines
// of key=value) from the device tree and the root's SystemVersion.plist; a root without
// the file is the phone's (iPhone14,7 on iOS 27.2.1), as every root was before there was one.
#pragma once
#include <cstdint>

namespace idroid::identity {

struct Identity {
  char machine[32] = "iPhone14,7";      // hw.machine, hw.product
  char board[32] = "D27AP";             // hw.model, hw.target
  char target_type[32] = "D27";         // hw.targettype
  char hostname[32] = "iPhone";
  char os_build[32] = "24B156";         // kern.osversion
  char os_version[32] = "27.2.1";       // kern.osproductversion
  // kern.bootargs: what iBoot passes the kernel. An iPhone Duo's SpringBoard takes its hinge
  // into account only with display-support=3 there (SBFBootArgs displaySupportEquals3).
  char boot_args[64] = "";
  char os_release[32] = "27.2.0";  // kern.osrelease
  char kern_version[192] =
      "Darwin Kernel Version 27.2.0: Tue Oct 13 21:26:30 PDT 2026; root:xnu-13432.42.3~28/RELEASE_ARM64_T8110";
  uint32_t panel_width = 1170, panel_height = 2532, panel_ppi = 460;
  // The second built-in panel, at the same density (an iPhone Duo's inner one); 0: none.
  uint32_t panel2_width = 0, panel2_height = 0;
  // The platform's UUID (IOPlatformUUID): gethostuuid.
  uint8_t uuid[16] = {0x6B, 0x0E, 0x3C, 0x9A, 0x1D, 0x27, 0x4F, 0x2A, 0x9C, 0x11, 0xD2, 0x7A, 0x00, 0x00, 0x00, 0x01};
};

// Optional phone display for this boot. The dimensions are backing pixels.
bool configure_display(const char* spec);
unsigned display_scale();

// Read once a process, from the root set at start.
const Identity& get();
// Whether the root is a phone's (the firmware iDroid was made for), a watch's, a Mac's, or a Vision Pro's.
bool phone();
bool watch();
bool mac();
bool vision();
// tvOS: an Apple TV (hw.machine AppleTV*) or a HomeView.
bool tv();
// A HomeView (hw.machine HomeAccessory*).
bool home();
// Whether the root's system is iOS, a phone's or an iPad's (iPadOS): what the two have in
// common and a watch's has not (launchd's personas).
bool ios();

}  // namespace idroid::identity
