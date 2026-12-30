// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"flag"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"sort"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"

	"github.com/blacktop/go-plist"
)

// The shared cache, prepared for a host that maps it itself. ikernel maps the cache at its
// unslid base (slide 0) and runs arm64e code with the pointer-authentication keys off, so a
// signed pointer is the plain pointer. This does once, in place, what the kernel and dyld
// would do at every boot:
//
//   - applies slide info v3 or v5 with slide 0: every chained rebase becomes the raw pointer
//     for its target layout, preserving the high byte of a tagged address;
//   - rewrites `mrs xN, tpidrro_el0` to `mov xN, x18` in executable mappings (Linux keeps
//     TPIDRRO_EL0 at zero; ikernel keeps the guest's thread pointer in x18, which Apple's
//     ABI leaves to the platform);
//   - rewrites the address-authentication instructions to their plain forms, and LDAPR to
//     LDAR for a host without RCpc (rewriteCode);
//   - and makes the code patches below.
//
// The rebases are not idempotent: a file is prepared once, from the firmware's own.

const (
	pageAttrNoRebase = 0xFFFF
	mrsTpidrroMask   = 0xFFFFFFE0
	mrsTpidrro       = 0xD53BD060
	movFromX18       = 0xAA1203E0
)

type codePatch struct {
	addr   uint64
	expect []uint32
	words  []uint32
	sum    string // the SHA-256, in hex, of the bytes that words replaces
}

func branch(from, to uint64) uint32 { return 0x14000000 | uint32(((to-from)>>2)&0x3FFFFFF) }

func branchLink(from, to uint64) uint32 { return 0x80000000 | branch(from, to) }

// cbz64 is `cbz xN, to` at from (to within 1 MiB).
func cbz64(from uint64, n uint32, to uint64) uint32 {
	return 0xB4000000 | uint32(((to-from)>>2)&0x7FFFF)<<5 | n&0x1F
}

// Code patches, by unslid address (a patch already made is left; expect, where given, is
// what must be there otherwise, and so is what sum is of: the way to check the firmware's
// instructions without having them here). New ones go here; `fwprep cache -patch-only` adds them to
// a prepared cache.
var codePatches = iosCodePatches(0x26B408DB0, 0x268201ED8,
	"d36fa96ef9ede171b9c3218e969583c166f11687fb90f9a8e857766d2bdaf722")
var padCodePatches = iosCodePatches(0x26B3CC990, 0x2681F0C18,
	"ec641e99c1dc2ed71563919f0dfb6c69fd2c4314566ac24278bdadb1a71520c5")
var airCodePatches = iosCodePatches(0x26B3B4610, 0x2681F8790,
	"65831aa7e16caa9e8cdc4cdff2a276acc1fe0ab6a30d4f97f07f604d0c657dde")

// The 24B156 caches of the iPhone 14, the iPad mini and the iPad Air have the same code and
// padding addresses here, and the same data where the words below name it. PosterBoard's
// CFStrings and the UIColor slot shared by the two Control Center images moved.
func iosCodePatches(posterStrings, ccUIColor uint64, posterSum string) []codePatch {
	// ldr x0,[x8,#pageoff] after adrp x8 in each Control Center trampoline.
	loadUIColor := uint32(0xF9400100) | uint32(ccUIColor&0xFFF)>>3<<10
	return append([]codePatch{
		// 24B156 CADisplayMode.colorGamut feeds FrontBoard's display mode and UIKit's
		// asset selection. CAEnableDeepFramebuffer=false (data.go) also clears
		// supportsExtendedColors. Keep that rendering constraint, but report the
		// sole built-in panel's gamut from the same Gestalt capability QuartzCore
		// checks before applying the preference. Revisit for external displays.
		// adrp/add x0, HasExtendedColorDisplay (0x1e227feb0); bl MGGetBoolAnswer.
		{addr: 0x18439D638, sum: "176efaad24fd40815b4520174cafca1e1f635d93d757b1de5f0760f5fb718bd4",
			words: []uint32{0xD02EF700, 0x913AC000, 0x80000000 | branch(0x18439D640, 0x1881507C0)}},
		// QuartzCore: no Metal device exists, so the window server composites in software.
		// CA::WindowServer::AccelServer::renderer() becomes a jump to Server::sw_renderer()
		// (the CPU renderer every server carries); render_update/render_surface take whatever
		// renderer() returns. (Where the GPU's host runs, ikernel undoes this at load:
		// kernel/loader.cpp.)
		{addr: 0x184301BB4, expect: []uint32{0xD503237F}, words: []uint32{branch(0x184301BB4, 0x1846713D8)}},
		// CAMetalContextCreate() waits 30 s for an IOAcceleratorES service: return NULL at once.
		{addr: 0x1846BA540, sum: "fa69285c8fe99ce3eacb700ad30f117f2df9484ea328726d30ec1d955dd76bb4",
			words: []uint32{0xD2800000, 0xD65F03C0}},
		// 24B156 PosterBoard, PBFInitialPosterHelper's provider/descriptor choice.
		// Mercury cannot create its wallpaper coordinator without Metal. Use the
		// existing CollectionsPoster path at 0x222D74B34, which gets the device's
		// wallpaper ID from WKDefaultWallpaperManager. Leave saved posters alone.
		// Test the renderer above at runtime (adrp/ldr w9, tbz w9,31): the CPU
		// branch has bit 31 clear, the entry restored by restore_metal_compositor
		// has it set. On GPU, index the adjacent space.dynamic and celosia.timeOfDay
		// CFStrings by PUIFeatureEnabled's boolean (x20 = posterStrings + x0*32),
		// then continue into the original product-type checks.
		{addr: 0x222D74AF8, sum: posterSum,
			words: []uint32{0xB0B0AC69, 0xB94BB529, 0x36F801A9,
				adrp(0x222D74B04, 20, posterStrings), 0x8B001694, 0x91000294 | uint32(posterStrings&0xFFF)<<10}},
		// 24B156 CoreMaterial: the software compositor cannot sample the backdrop.
		// After isBackdropRequiredEver, send only software backdrops down the existing
		// no-backdrop path (including the captureOnly check, filter reset and disable).
		// Use the zero padding after CoreMaterial __TEXT. The method saves x22 and
		// otherwise leaves it unused. Set w22 only when overriding a requested backdrop.
		{addr: 0x1BBD139EC, sum: "2b7115b526bf1275a0cf5b4ae0e383c7b54451eb686212224d2f46cb7da14f1a",
			words: []uint32{branch(0x1BBD139EC, 0x1BBD22E28)}},
		{addr: 0x1BBD13AB4, sum: "1cf1e663d70d51c0f775f79069c0155873d80e3f0ee054755cb5e23a3d0e53b4",
			words: []uint32{branchLink(0x1BBD13AB4, 0x1BBD22E48)}},
		{addr: 0x1BBD22E28, sum: "d4817aa5497628e7c77e6b606107042bbba3130888c5f47a375e6179be789fbb",
			words: []uint32{
				0x52800016, 0x360000A0, // mov w22,0; tbz w0,0, ...e40
				0xF0E42EE9, 0xB94BB529, 0x37F80069, // renderer as above; tbnz w9,31, ...e44
				0x52800036, branch(0x1BBD22E40, 0x1BBD13A8C), branch(0x1BBD22E44, 0x1BBD139F0),
				// tintColor interpolates recipe tintAlpha, which can be transparent.
				// Keep its RGB but ask MTColor for alpha 1 before the original claim
				// and CGColor conversion. Leave naturally translucent layers alone.
				0x35000056, branch(0x1BBD22E4C, 0x1C007A5D0), // cbnz w22, ...e50; b tintColor
				branchLink(0x1BBD22E50, 0x1C007A5D0), 0x1E6E1000, // tintColor; fmov d0,1
				branchLink(0x1BBD22E58, 0x1C0046FF0), branch(0x1BBD22E5C, 0x1BBD13AB8),
			}},
		// 24B156 ControlCenterUIKit: CCUIOverlayBackgroundView.configureBackdrop,
		// just after addSubview: (x19 is the retained container). On CPU give it
		// a black fill and skip both the "overlayBackground" MTMaterialView and
		// the advanced CABackdropLayer setup. GPU resumes after the original release.
		{addr: 0x227963EE8, sum: "8d610c227789109d63a6d59825dc9f6b9784f053e2a20effcb4eff44bfcb7301",
			words: []uint32{branch(0x227963EE8, 0x227977580)}},
		// setPresentationProgress: use the container alpha path on CPU (the
		// optional extra dimming view is nil). Keep the scene capability test on GPU.
		{addr: 0x227964F58, sum: "aba66cc0ead1b888daa4d97bc5b540ca6eecdfbd0e4bc84740dc177070d3a874",
			words: []uint32{branchLink(0x227964F58, 0x2279775C8)}},
		// ControlCenterUIKit __TEXT padding. Start hidden and let the gesture
		// fade in the dim. Use 7/8 opacity to obscure detail without a blur.
		{addr: 0x227977580, sum: "2ea9ab9198d1638007400cd2c3bef1cc745b864b76011a0e1bc52180ac6452d4",
			words: []uint32{
				0xD0AE4C49, 0xB94BB529, 0x36F80069, // renderer; tbz w9,31, ...594
				branchLink(0x22797758C, 0x22813F380), branch(0x227977590, 0x227963EEC),
				adrp(0x227977594, 8, ccUIColor), loadUIColor, 0x6F00E400, 0x1E6D9001, // UIColor, d0=0, d1=0.875
				branchLink(0x2279775A4, 0x22800CBD0),                         // colorWithWhite:alpha:
				0xAA0003E2, 0xAA1303E0, branchLink(0x2279775B0, 0x2280021B0), // setBackgroundColor:
				0x6F00E400, 0xAA1303E0, branchLink(0x2279775BC, 0x228002140), // setAlpha:0
				branchLink(0x2279775C0, 0x22813F380), branch(0x2279775C4, 0x2279644BC), // release x19; epilogue
				0xD0AE4C49, 0xB94BB529, 0x36F80049, // renderer; tbz w9,31, ...5d8
				branch(0x2279775D4, 0x228124E90), 0x52800020, 0xD65F03C0, // supportsAdvancedBackdropRendering or YES
			}},
		// 24B156 ControlCenterUI: CCUIContentModuleContentContainerView._configureGlass
		// tests moduleProvidesOwnPlatter. Clear our fill when the module takes over.
		{addr: 0x2265B315C, sum: "e83ab5d7275bda71b72ce0b4e99b70449c887fa508ec6b503c1164bcebf2ca6b",
			words: []uint32{branch(0x2265B315C, 0x22665B780)}},
		// CCUIContentModuleContainerViewController._applyTreatmentToContainerView:
		// applies the same glass styles to individual containerViewsForPlatterTreatment.
		{addr: 0x2265C08D4, sum: "348971c7ccbf7017a688d127509417ffae22b51a704489442fdf2edb25efba1b",
			words: []uint32{branch(0x2265C08D4, 0x22665B7A0)}},
		// ControlCenterUI __TEXT padding. Renderer checks preserve NZCV for the
		// displaced GPU branches. CPU shares one fill using the overlay's Reduce
		// Transparency systemDarkGrayColor. Leave container corner radii intact.
		{addr: 0x22665B780, sum: "2ea9ab9198d1638007400cd2c3bef1cc745b864b76011a0e1bc52180ac6452d4",
			words: []uint32{
				0xD0AEE529, 0xB94BB529, 0x36F80069, // renderer; tbz w9,31, ...794
				0x54ABCEC1, branch(0x22665B790, 0x2265B3160), // b.ne 0x2265b3164; else remove glass
				0x54000141, 0xD2800002, branch(0x22665B79C, 0x2280021B0), // b.ne ...7bc; else setBackgroundColor:nil
				0xD0AEE529, 0xB94BB529, 0x36F80069, // renderer; tbz w9,31, ...7b4
				0x54B289E0, branch(0x22665B7B0, 0x2265C08D8), // b.eq 0x2265c08e8; else test subdued
				branchLink(0x22665B7B4, 0x22665B7BC), branch(0x22665B7B8, 0x2265C08F4), // fill; resume release
				0xD503237F, 0xA9BF7BE0, // pacibsp; stp x0,lr,[sp,-16]!
				adrp(0x22665B7C4, 8, ccUIColor), loadUIColor, branchLink(0x22665B7CC, 0x22804F000), // UIColor.systemDarkGrayColor
				0xAA0003E2, 0xA8C17BE0, 0xD50323FF, branch(0x22665B7DC, 0x2280021B0), // x2=color; restore; setBackgroundColor:
			}},
		// 24B156 UIKitCore: _UIAlertControllerPhoneTVMacView's _updateGlassBackground
		// installs a _UIViewGlass whose _resolvedMaterialUsingTraitCollection:size:
		// returns nil. In the glass, non-popover case only, use UIColor.systemBackgroundColor
		// on the view itself on CPU. Rejoin for the style's corner curve and radius.
		// Use the padding after UIKitCore __TEXT. GPU resumes the _UIViewGlass allocation.
		{addr: 0x18543AFEC, sum: "77f2dcb67da428a53eabca63109538c1b0f6ce2e0c4229429a11c387d663c22d",
			words: []uint32{branch(0x18543AFEC, 0x1867A0ED4)}},
		{addr: 0x1867A0ED4, sum: "7955cb2de90dd9efc6df9fdbf5f5d10c114f4135a9a6b52db1003be749e32f7a",
			words: []uint32{
				0xB0FEDB09, 0xB94BB529, 0x36F80069, // renderer; tbz w9,31, ...ee8
				0xF02CFA68, branch(0x1867A0EE4, 0x18543AFF0), // relocated adrp x8, _UIViewGlass page
				0xF02CFA48, 0xF9444D00, branchLink(0x1867A0EF0, 0x1880FE870), // UIColor GOT; systemBackgroundColor
				0xAA0003E2, 0xAA1303E0, branchLink(0x1867A0EFC, 0x1880D48C0), // [self setBackgroundColor:x2]
				0xD2800014, branch(0x1867A0F04, 0x18543B018), // x20 = nil for release of skipped glass
			}},
		// 24B156 UIKitCore: UIView._setBackground: unwraps _UIViewGlass at
		// 0x184985BBC. _UITabBarPlatterView (wantsMaterial) builds the same Swift
		// material directly at 0x18603F188. SpringBoardHome dock and search pill
		// glass use the same witness and setter (0x1C5CDA080 and 0x1C5CDA3E4).
		// Intercept the setter before it compares or installs the material.
		// x19 owns the argument, x22 is self.
		{addr: 0x184766D10, sum: "b811034370cee20bad0c9b3c5a79c364eb5315f2cbdeefca144413db5b95d658",
			words: []uint32{branch(0x184766D10, 0x1867A0F08)}},
		// UIKitCore __TEXT padding. Match the glass witness table only, leaving
		// nil, groups and other materials alone. Feed a dynamic UIColor back through
		// _setBackground: so removal and trait changes still work. Its witness is
		// different (0x184985C84). Use the setter's own argument cleanup on return.
		{addr: 0x1867A0F08, sum: "f2c0d5456a983ecd12e314fcfa19879179fc8424343baeb1325457472ae85601",
			words: []uint32{
				0xF9400E69, cbz64(0x1867A0F0C, 9, 0x1867A0F4C), // nil metadata
				0xB0FEDB09, 0xB94BB529, 0x37F801A9, // renderer; tbnz w9,31, ...f4c
				0xF9401269, 0xD02DD94A, 0x9102214A, // [x19+32], 0x1e22ca088
				0xEB0A013F, 0x54000101, // cmp x9,x10; b.ne ...f4c
				0xF02CFA48, 0xF9444D00, branchLink(0x1867A0F38, 0x1880CF6D0), // UIColor.secondarySystemBackgroundColor
				0xAA0003E2, 0xAA1603E0, branchLink(0x1867A0F44, 0x188059000), // [self _setBackground:color]
				branch(0x1867A0F48, 0x1847671B8),             // destroy original glass
				0xAA1403E0, branch(0x1867A0F50, 0x184766D14), // original mov x0,x20
			}},
		// 24B156 UIKitCore: the floating provider also gives _UILiquidLensView
		// a separate _UITabSelectionView as its resting background (0x18499CA5C).
		// In updateBackground, only intervene when neither an override nor a
		// selectionBackgroundColor was supplied and it would enable CABackdropLayer.
		{addr: 0x1849A3D84, sum: "fe8f16e183c84b5011837a940c18fcf3049b5525eebb34671dda8f412315d3bf",
			words: []uint32{branch(0x1849A3D84, 0x1867A0F54)}},
		// UIKitCore __TEXT padding. CPU takes the existing solid selection path
		// (disable backdrop, set background, release color) with a distinct grey.
		// GPU keeps the gaussianBlur and colorMatrix filters.
		{addr: 0x1867A0F54, sum: "85759b3811ff7dc47b03792ac85317be51431a3f9e01dcafce317ed736a391b0",
			words: []uint32{
				0xB0FEDB09, 0xB94BB529, 0x36F80069, // renderer; tbz w9,31, ...f68
				0xAA1503E0, branch(0x1867A0F64, 0x1849A3D88), // original mov x0,x21
				0xF02CFA48, 0xF9444D00, branchLink(0x1867A0F70, 0x1880FEA50), // UIColor.systemGray4Color
				branchLink(0x1867A0F74, 0x1881399E0),         // objc_retain
				0xAA0003F4, branch(0x1867A0F7C, 0x1849A3D14), // x20 = retained selection color
			}},
		// PencilKit: +[PKMetalResourceHandler sharedResourceHandlerWithDevice:] makes a handler
		// even for a nil device, and the handler's block then builds its compute pipelines from
		// functions a nil device never made: Metal aborts on "computeFunction must not be nil".
		// Without a GPU that is every app that shows PencilKit's canvas: opening a picture in
		// Files (Preview's markup) ends the app. The method is objc_direct: callers bl to it
		// with no selector, so x0 is the class and x1 the device (it retains x1, then
		// objc_opt_self's x0). Its pacibsp (a no-op with the keys off) becomes
		// cbz x1 to -[PKSelectionView editingInteractionConfiguration], whose body is
		// mov x0, #0; ret: no device, no handler. A device goes on as before, so where the GPU's
		// host runs nothing is put back.
		{addr: 0x1CADFADFC, expect: []uint32{0xD503237F}, words: []uint32{cbz64(0x1CADFADFC, 1, 0x1CAE33654)}},
		// CA::OGL::Context::push_surface asserts (ogl-context.cpp:1309) on a surface missing from
		// the context's lists; the software context's IOSurface wrapper never adds its surface
		// (the Metal one does), which ends backboardd at the app-to-home zoom. The not-found
		// branch adds it instead (mov x0, x21; mov x1, x20; bl Context::add_surface; b found).
		// Harmless where Metal runs: only a surface that used to assert goes this way.
		{addr: 0x18434F8C4, sum: "f783863af5fa4cb48aa0e3fcba49ef2d8018c10b258a43a90c3eccf467d8e7c6",
			words: []uint32{0xAA1503E0, 0xAA1403E1, 0x9402997F, branch(0x18434F8D0, 0x18434F8FC)}},
		// NeutrinoCore: -[NUDevice_iOS _newRendererWithOptions:error:] asserts "Software renderer
		// is unsupported" without a Metal device (SBRendererService: black wallpaper; widget
		// renderers). Its failing branch returns [[NUSoftwareRenderer alloc] initWithOptions:]
		// instead (a NURenderer over a software_renderer CIContext): adrp/ldr the class from the
		// superref at 0x1E16A4FF0, bl objc_alloc, mov x2, x19, bl initWithOptions:, b to the
		// Metal branch's tail.
		{addr: 0x1BFA6F470, sum: "ce774756cd4460c0715aaca6b741e78a0cf8531e26db1b27cf893ed8ec1a56c6",
			words: []uint32{0xB010E1A8, 0xF947F900, 0x941A8FDA, 0xAA1303E2, 0x94173010, branch(0x1BFA6F484, 0x1BFA6F44C)}},
		// CoreImage: -[CIContext initWithOptions:] without a Metal device falls back to the GL
		// context (nil on iOS 27): make it the CPU one (CI::SWContext) instead, and drop the nil
		// exit for "GLES 3 but no Metal".
		{addr: 0x1A59AD2A8, sum: "ea1794906f8138adfa4c443d8d0d618e1c5f49a2cbbfbe613433a9ff0e4beca6",
			words: []uint32{0x949AE3BA}}, // bl internalSWContextWithOptions:
		{addr: 0x1A59AD100, sum: "e6e0c83a03401f664e9075aeed341daf28fddc1292b8a5d2bb47827196dc7c65",
			words: []uint32{0xD503201F}}, // tbz -> nop
	}, append(weatherSkyPatches(), lockClockPatches()...)...)
}

var le = binary.LittleEndian

type mapping struct {
	addr, size, foff, sfoff, sfsize uint64
	initp                           uint32
}

// mappingTable is a cache's mapping table: count entries of entrySize bytes at off.
// The header's fields are the file's, so the table must be in the file to be read.
func mappingTable(b []byte, offPos, countPos, entrySize int) (uint32, uint32, error) {
	if len(b) < countPos+4 {
		return 0, 0, fmt.Errorf("cache header is too short")
	}
	off, count := le.Uint32(b[offPos:]), le.Uint32(b[countPos:])
	if uint64(off)+uint64(count)*uint64(entrySize) > uint64(len(b)) {
		return 0, 0, fmt.Errorf("mapping table out of range: %d entries at %#x in %d bytes", count, off, len(b))
	}
	return off, count, nil
}

// inFile says whether a mapping's contents and slide info are in the cache file b.
func (m mapping) inFile(b []byte) bool {
	return m.foff <= uint64(len(b)) && m.size <= uint64(len(b))-m.foff &&
		(m.sfsize == 0 || (m.sfoff <= uint64(len(b)) && m.sfsize <= uint64(len(b))-m.sfoff))
}

func slideMappings(b []byte) ([]mapping, error) {
	off, count, err := mappingTable(b, 0x138, 0x13c, 56)
	if err != nil || off == 0 {
		return nil, err
	}
	var out []mapping
	for i := uint32(0); i < count; i++ {
		p := b[off+i*56:]
		m := mapping{addr: le.Uint64(p), size: le.Uint64(p[8:]), foff: le.Uint64(p[16:]),
			sfoff: le.Uint64(p[24:]), sfsize: le.Uint64(p[32:]), initp: le.Uint32(p[52:])}
		if !m.inFile(b) {
			return nil, fmt.Errorf("cache mapping %d (at %#x) is out of range", i, m.addr)
		}
		out = append(out, m)
	}
	return out, nil
}

func plainMappings(b []byte) ([]mapping, error) {
	off, count, err := mappingTable(b, 0x10, 0x14, 32)
	if err != nil {
		return nil, err
	}
	var out []mapping
	for i := uint32(0); i < count; i++ {
		p := b[off+i*32:]
		m := mapping{addr: le.Uint64(p), size: le.Uint64(p[8:]), foff: le.Uint64(p[16:]), initp: le.Uint32(p[28:])}
		if !m.inFile(b) {
			return nil, fmt.Errorf("cache mapping %d (at %#x) is out of range", i, m.addr)
		}
		out = append(out, m)
	}
	return out, nil
}

func applyCacheSlide(b []byte, m mapping) (int, error) {
	if !m.inFile(b) || m.sfsize == 0 {
		return 0, fmt.Errorf("slide info out of range (mapping at %#x)", m.addr)
	}
	s := b[m.sfoff : m.sfoff+m.sfsize]
	if len(s) < 24 {
		return 0, fmt.Errorf("short slide info (mapping at %#x)", m.addr)
	}
	version, pageSize, count := le.Uint32(s), le.Uint32(s[4:]), le.Uint32(s[8:])
	if version != 3 && version != 5 {
		return 0, fmt.Errorf("slide info v%d not handled (mapping at %#x)", version, m.addr)
	}
	if pageSize == 0 || uint64(count)*2+24 > uint64(len(s)) || uint64(count)*uint64(pageSize) > m.size {
		return 0, fmt.Errorf("slide info page table out of range (mapping at %#x)", m.addr)
	}
	valueAdd := le.Uint64(s[16:])
	fixed := 0
	for page := uint32(0); page < count; page++ {
		start := le.Uint16(s[24+page*2:])
		if start == pageAttrNoRebase {
			continue
		}
		base := m.foff + uint64(page)*uint64(pageSize)
		limit := base + uint64(pageSize)
		loc := base + uint64(start)
		for {
			if loc > limit || limit-loc < 8 {
				return fixed, fmt.Errorf("rebase chain out of range (mapping at %#x)", m.addr)
			}
			raw := le.Uint64(b[loc:])
			// dyld_cache_format.h: v3 stores a split absolute address or a
			// 32-bit offset. v5 uses a base-relative offset for both layouts.
			var next, value uint64
			if version == 3 {
				next = (raw >> 51) & 0x7ff
				if raw>>63 != 0 {
					value = valueAdd + uint64(uint32(raw))
				} else {
					value = (raw & (1<<43 - 1)) | ((raw>>43)&0xff)<<56
				}
			} else {
				next = (raw >> 52) & 0x7ff
				value = valueAdd + (raw & (1<<34 - 1))
				if raw>>63 == 0 {
					value |= ((raw >> 34) & 0xff) << 56
				}
			}
			le.PutUint64(b[loc:], value)
			fixed++
			if next == 0 {
				break
			}
			loc += next * 8
		}
	}
	return fixed, nil
}

func rewriteTpidrro(b []byte, m mapping) int {
	n := 0
	for off := m.foff; off+4 <= m.foff+m.size; off += 4 {
		if w := le.Uint32(b[off:]); w&mrsTpidrroMask == mrsTpidrro {
			le.PutUint32(b[off:], movFromX18|(w&0x1F))
			n++
		}
	}
	return n
}

// With the address keys off (ikernel turns them off on a host that has them) an
// authenticated branch is the plain branch, a PAC/AUT leaves its register alone and LDRAA
// is a load from the unsigned address. A host without PAuth traps on each of them (ikernel
// then does it in software: kernel/isa_compat.cpp), and the cache has some 34 million of
// them, one in most functions' return: so they become their plain forms here, on every
// host. XPACD becomes a NOP too: the data pointers it strips were never signed (a canonical
// user address has nothing where the signature would be), and dyld4 strips one in each
// step of its loader lists (AuthenticatedValue). PACGA (a keyed hash: there is no plain
// form), LDRAA whose offset no LDR takes and FJCVTZS are left; so is code outside the
// cache (dyld itself, the programs).
// Two more are rewritten only for a host without PAuth (Options.NoPauth), where each is a
// trap and ikernel does in software exactly what the plain form does; a host with PAuth
// runs them as they are. XPACI becomes a NOP: the compiler strips a code pointer to check
// it before a tail call. And the stubs between the images lose their BRAA (rewriteStubs).
// LDAPR (RCpc, Armv8.3) becomes LDAR, whose ordering is stronger, only for a host without
// RCpc (Options.Ldar): on one that has it LDAR would be the slower. The cache has some
// 166,000 of them.
// An iPhone 18 Pro's generation is built with two Armv9.5 features besides, which of Apple's
// processors only its own generation's have (a Mac's M6; an M5 has everything else that
// generation uses): FEAT_PAuth_LR, which signs a return address with the address of the
// signing instruction too (some 21 million PACIBSPPC, AUTIBSPPC and RETABSPPC), and FEAT_CPA's
// checked pointer arithmetic (some 4.7 million ADDPT). With the keys off and CPA's checks off
// they do what plain instructions do, so they become those, on every host (plainNewer); the
// rest (corecrypto, an ADDPT on SP with a shift no ADD takes, code outside the cache) is
// ikernel's, as above.
// Only instruction sections are looked at: the cache's executable mappings also hold
// strings and constants, which a pattern of 19 fixed bits would match now and then.
const (
	machMagic64    = 0xFEEDFACF
	cpuTypeArm64   = 0x0100000C
	lcSegment64    = 0x19
	lcIDDylib      = 0xD
	sectInstrPure  = 0x80000000
	sectInstrSome  = 0x00000400
	insnNop        = 0xD503201F
	insnRet        = 0xD65F03C0
	insnRetaa      = 0xD65F0BFF
	insnRetab      = 0xD65F0FFF
	insnBr         = 0xD61F0000 // BLR: | 1<<21
	authBranchMask = 0xFFDFF800
	authBranchReg  = 0xD71F0800 // BRAA/BRAB/BLRAA/BLRAB Xn, Xm
	authBranchZero = 0xD61F0800 // BRAAZ/BRABZ/BLRAAZ/BLRABZ Xn (Rm = 31)
	pacAutMask     = 0xFFFFE000
	pacAut         = 0xDAC10000 // PACIA..AUTDB Xd, Xn
	pacAutZero     = 0xDAC12000 // PACIZA..AUTDZB Xd (Rn = 31)
	xpacdMask      = 0xFFFFFFE0
	xpacd          = 0xDAC147E0 // XPACD Xd
	xpaci          = 0xDAC143E0 // XPACI Xd
	stubLoad       = 0xF9400230 // LDR X16, [X17]
	stubBranch     = 0xD71F0A11 // BRAA X16, X17
	ldraaMask      = 0xFF200400
	ldraa          = 0xF8200400 // LDRAA/LDRAB Xt, [Xn, #imm]{!}
	ldrUnsignedOff = 0xF9400000 // LDR Xt, [Xn, #imm12*8]
	ldurUnscaled   = 0xF8400000 // LDUR Xt, [Xn, #imm9]
	ldrPreIndex    = 0xF8400C00 // LDR Xt, [Xn, #imm9]!
	ldaprMask      = 0x3FFFFC00
	ldapr          = 0x38BFC000 // LDAPR{B,H} Wt/Xt, [Xn] (size in bits 31:30)
	ldar           = 0x08DFFC00 // LDAR{B,H} Wt/Xt, [Xn]
)

// plainLdapr is LDAPR's LDAR, or 0 where w is no LDAPR.
func plainLdapr(w uint32) uint32 {
	if w&ldaprMask != ldapr {
		return 0
	}
	return ldar | w&0xC00003FF
}

// plainPauth is w's plain form, or 0 where w is none of the rewritten ones.
func plainPauth(w uint32) uint32 {
	switch {
	case w == insnRetaa || w == insnRetab:
		return insnRet
	case w&authBranchMask == authBranchReg,
		w&authBranchMask == authBranchZero && w&0x1F == 0x1F:
		return insnBr | w&(1<<21) | w&(0x1F<<5)
	case w&pacAutMask == pacAut,
		w&pacAutMask == pacAutZero && (w>>5)&0x1F == 0x1F,
		w&xpacdMask == xpacd:
		return insnNop
	case w&ldraaMask == ldraa:
		rn, rt := (w>>5)&0x1F, w&0x1F
		off := (int32((w>>12)&0x1FF) - int32((w>>13)&0x200)) * 8 // S:imm9, signed, in bytes
		switch {
		case w&(1<<11) != 0: // pre-index, written back
			if rn == rt || off < -256 || off > 255 {
				return 0
			}
			return ldrPreIndex | uint32(off)&0x1FF<<12 | rn<<5 | rt
		case off >= 0:
			return ldrUnsignedOff | uint32(off/8)<<10 | rn<<5 | rt
		case off >= -256:
			return ldurUnscaled | uint32(off)&0x1FF<<12 | rn<<5 | rt
		}
	}
	return 0
}

// plainNewer is the plain form of a FEAT_PAuth_LR or FEAT_CPA instruction, or 0 where w is
// none or has none: as pauth_lr_kind and cpa_plain in kernel/plain_forms.h. The encodings
// are the Arm A-profile reference's.
func plainNewer(w uint32) uint32 {
	switch {
	case w == 0xDAC1A3FE, w == 0xDAC1A7FE, w == 0xDAC183FE, w == 0xDAC187FE, // PAC{NB}I{A,B}SPPC
		w == 0xDAC18BFE, w == 0xDAC18FFE, w == 0xDAC1BBFE, w == 0xDAC1BFFE, // {PAC,AUT}I{A,B}171615
		w&0xFFFFFC1F == 0xDAC1901E, w&0xFFFFFC1F == 0xDAC1941E, // AUTI{A,B}SPPCR Xn
		w&0xFFC0001F == 0xF380001F: // AUTI{A,B}SPPC label
		return insnNop
	case w&0xFFC0001F == 0x5500001F, // RETA{A,B}SPPC label
		w&0xFFFFFBE0 == 0xD65F0BE0 && w&0x1F != 0x1F: // RETA{A,B}SPPCR Xm
		return insnRet
	case w&0xBFE0E000 == 0x9A002000: // ADDPT, SUBPT Xd|SP, Xn|SP, Xm, LSL #imm3
		sub, rm, imm, regs := w&0x40000000, w&(0x1F<<16), (w>>10)&7, w&0x3FF
		if regs&0x1F != 0x1F && regs>>5 != 0x1F {
			return 0x8B000000 | sub | rm | imm<<10 | regs // ADD, SUB (shifted register)
		}
		if imm <= 4 {
			return 0x8B206000 | sub | rm | imm<<10 | regs // (extended register, UXTX: takes SP)
		}
	case w&0xFFE00000 == 0x9B600000: // MADDPT, MSUBPT
		return w &^ 0x00600000 // MADD, MSUB
	}
	return 0
}

// Images whose code checks itself: corecrypto's FIPS self-test at start-up hashes its own
// __TEXT and fails on any change to it (launchd then stops the boot).
var codeKeep = map[string]bool{"/usr/lib/system/libcorecrypto.dylib": true}

// rewriteStubs rewrites the stubs of an executable mapping that holds no image. A call
// from one image to another goes through a stub, which loads the target from the caller's
// __auth_got and ends in BRAA X16, X17; the cache moves the stubs out of the images into
// mappings of their own, with no Mach-O header and so no section to tell code from data.
// Only the stub's last two instructions together are matched (64 fixed bits).
func rewriteStubs(b []byte, m mapping) int {
	n := 0
	for off, end := m.foff, m.foff+m.size; off+8 <= end; off += 4 {
		if le.Uint32(b[off:]) == stubLoad && le.Uint32(b[off+4:]) == stubBranch {
			le.PutUint32(b[off+4:], plainPauth(stubBranch))
			n++
		}
	}
	return n
}

// rewriteCode rewrites the instruction sections of the images whose Mach-O header lies in
// the executable mapping m (an image's __TEXT, header first, is in one mapping), and for
// a host without PAuth the stubs of a mapping without any.
func rewriteCode(b []byte, m mapping, o Options) int {
	n, images := rewriteSections(b, m, func(w uint32) uint32 {
		p := plainPauth(w)
		if p == 0 && o.NoPauth && w&xpacdMask == xpaci {
			p = insnNop
		}
		if p == 0 && o.Ldar {
			p = plainLdapr(w)
		}
		if p == 0 {
			p = plainNewer(w)
		}
		return p
	})
	if images == 0 && o.NoPauth {
		n += rewriteStubs(b, m)
	}
	return n
}

// rewriteSections puts plain(w) in place of each word w of those sections for which it is
// not 0, and says how many it replaced and how many images the mapping has.
func rewriteSections(b []byte, m mapping, plain func(w uint32) uint32) (n, images int) {
	end := m.foff + m.size
	for h := m.foff; h+32 <= end; h += 0x1000 {
		if le.Uint32(b[h:]) != machMagic64 || le.Uint32(b[h+4:]) != cpuTypeArm64 {
			continue
		}
		images++
		ncmds, cmdsEnd := le.Uint32(b[h+16:]), h+32+uint64(le.Uint32(b[h+20:]))
		if cmdsEnd > end {
			continue
		}
		// The load commands: (offset, cmd, size) of each that fits.
		var cmds [][3]uint64
		for i, lc := uint32(0), h+32; i < ncmds && lc+8 <= cmdsEnd; i++ {
			cmd, size := le.Uint32(b[lc:]), uint64(le.Uint32(b[lc+4:]))
			if size < 8 || lc+size > cmdsEnd {
				break
			}
			cmds = append(cmds, [3]uint64{lc, uint64(cmd), size})
			lc += size
		}
		if codeKeep[installName(b, cmds)] {
			continue
		}
		for _, c := range cmds {
			lc, size := c[0], c[2]
			if c[1] != lcSegment64 || size < 72 {
				continue
			}
			nsects := uint64(le.Uint32(b[lc+64:]))
			for s := lc + 72; s+80 <= lc+size && nsects > 0; s, nsects = s+80, nsects-1 {
				addr, ssize, flags := le.Uint64(b[s+32:]), le.Uint64(b[s+40:]), le.Uint32(b[s+64:])
				if flags&(sectInstrPure|sectInstrSome) == 0 || addr < m.addr || addr+ssize > m.addr+m.size {
					continue
				}
				from := m.foff + addr - m.addr
				for off := from; off+4 <= from+ssize; off += 4 {
					if p := plain(le.Uint32(b[off:])); p != 0 {
						le.PutUint32(b[off:], p)
						n++
					}
				}
			}
		}
	}
	return n, images
}

// installName is the image's LC_ID_DYLIB name, or "".
func installName(b []byte, cmds [][3]uint64) string {
	for _, c := range cmds {
		lc, size := c[0], c[2]
		if c[1] != lcIDDylib || size < 24 {
			continue
		}
		at := uint64(le.Uint32(b[lc+8:]))
		if at >= size {
			return ""
		}
		name := b[lc+at : lc+size]
		if i := bytes.IndexByte(name, 0); i >= 0 {
			name = name[:i]
		}
		return string(name)
	}
	return ""
}

// rendererWord is QuartzCore's AccelServer::renderer() entry, patched above: its word has
// bit 31 clear while the CPU renderer is in, and set where ikernel has put the GPU path back.
const rendererWord = 0x184301BB4

// adrp is `adrp xN, to` at from (the page of to).
func adrp(from uint64, n uint32, to uint64) uint32 {
	pages := uint32(((to &^ 0xFFF) - (from &^ 0xFFF)) >> 12)
	return 0x90000000 | (pages&3)<<29 | (pages>>2&0x7FFFF)<<5 | n&0x1F
}

// cpuOnly makes the function at fn run body instead when the CPU renderer is in: its first
// instructions test rendererWord (adrp/ldr w9; tbz w9,31) and, on GPU, branch to the
// function's own first ones (prologue, which must not be PC-relative), moved to tramp, and
// back. prologue is what the firmware has there (len(body)+4 words; sum is of them); tramp
// is zero padding.
func cpuOnly(fn uint64, sum string, tramp uint64, prologue []uint32, body ...uint32) []codePatch {
	if len(prologue) != len(body)+4 {
		panic("cpuOnly: the prologue must be as long as the words that replace it")
	}
	n := uint64(len(prologue))
	moved := append(append([]uint32{}, prologue...), branch(tramp+4*n, fn+4*n))
	zeros := sha256.Sum256(make([]byte, 4*len(moved)))
	return []codePatch{
		{addr: fn, sum: sum, words: append([]uint32{adrp(fn, 9, rendererWord), 0xB94BB529, // ldr w9,[x9,#0xBB4]
			0x36F80049, branch(fn+12, tramp)}, body...)}, // tbz w9,31,+8; b tramp
		{addr: tramp, sum: hex.EncodeToString(zeros[:]), words: moved},
	}
}

// weatherPause is pause(_:completion:) on CPU: call the completion, if any (a Swift thick
// closure: x1 the function, x2 its context, passed in x20).
var weatherPause = []uint32{
	0xB40000A1, 0xA9BF7BF4, 0xAA0203F4, // cbz x1, ret; stp x20,lr,[sp,-16]!; mov x20,x2
	0xD63F0020, 0xA8C17BF4, 0xD65F03C0, // blr x1; ldp x20,lr,[sp],16; ret
}

// 24B156 WeatherUI: WeatherConditionBackgroundManager (exported methods) keeps Weather's
// animated sky, a VFX.VFXScene made on its first use, whose engine faults on the nil Metal
// device: Weather crashed at launch, when its list opened and when it loaded a city. On CPU
// the methods that make or drive the scene do nothing (pause still calls its completion), so
// the scene is never made and Weather keeps its plain sky gradient. The moved prologues go
// in the zero padding after WeatherUI's __TEXT (0x2053FAA88-0x2053FB000).
func weatherSkyPatches() []codePatch {
	var p []codePatch
	for _, c := range [][]codePatch{
		// play(_:)
		cpuOnly(0x2051E8F9C, "4bf13bc4d51f12d1c4351d9e0d7e01696acdb37aef92110c849a104ec2fba350", 0x2053FAA90,
			[]uint32{0xD503237F, 0xA9BD57F6, 0xA9014FF4, 0xA9027BFD, 0x910083FD}, // pacibsp; stp x22, x21, [sp, #-48]!; stp x20, x19, [sp, #16]; stp x29, x30, [sp, #32]; add x29, sp, #32
			0xD65F03C0),
		// pause(_:completion:)
		cpuOnly(0x2051E8FF4, "8ff5da268eb1827b600c4eae905c0ee234c1cc7dc265f120cf71830321671771", 0x2053FAAA8,
			[]uint32{0xD503237F, 0xA9BC5FF8, 0xA90157F6, 0xA9024FF4, 0xA9037BFD, 0x9100C3FD, 0xAA0203F3, 0xAA0103F5, 0xAA0003F6, 0xA942E297}, // pacibsp; stp x24, x23, [sp, #-64]!; stp x22, x21, [sp, #16]; stp x20, x19, [sp, #32]; stp x29, x30, [sp, #48]; add x29, sp, #48; mov x19, x2; mov x21, x1; mov x22, x0; ldp x23, x24, [x20, #40]
			weatherPause...),
		// executeRequests(forcePrepare:)
		cpuOnly(0x204EB86C4, "69ba95913d79ffbee013c76198e8d9d10fadafc6e3fd8b5a5aaee00d175045ba", 0x2053FAAD4,
			[]uint32{0xD503237F, 0x6DB923E9, 0xA9016FFC, 0xA90267FA, 0xA9035FF8}, // pacibsp; stp d9, d8, [sp, #-112]!; stp x28, x27, [sp, #16]; stp x26, x25, [sp, #32]; stp x24, x23, [sp, #48]
			0xD65F03C0),
		// sceneWillEnterForeground()
		cpuOnly(0x204E94494, "28eb5335ecf1fffdcde931acd3cc67797b022b6f7e0afa721a7d203066450f11", 0x2053FAAEC,
			[]uint32{0xD503237F, 0xA9BB67FA, 0xA9015FF8, 0xA90257F6, 0xA9034FF4}, // pacibsp; stp x26, x25, [sp, #-80]!; stp x24, x23, [sp, #16]; stp x22, x21, [sp, #32]; stp x20, x19, [sp, #48]
			0xD65F03C0),
		// sceneDidEnterBackground()
		cpuOnly(0x2051E6E90, "28eb5335ecf1fffdcde931acd3cc67797b022b6f7e0afa721a7d203066450f11", 0x2053FAB04,
			[]uint32{0xD503237F, 0xA9BB67FA, 0xA9015FF8, 0xA90257F6, 0xA9034FF4}, // pacibsp; stp x26, x25, [sp, #-80]!; stp x24, x23, [sp, #16]; stp x22, x21, [sp, #32]; stp x20, x19, [sp, #48]
			0xD65F03C0),
		// setSceneFrozen(_:)
		cpuOnly(0x2051E6AD4, "c29e59e30cc71bd9dad5f181efee5ef24cb6591160715a1ef5c3e63e79fe71d9", 0x2053FAB1C,
			[]uint32{0xD503237F, 0xD100C3FF, 0xA9014FF4, 0xA9027BFD, 0x910083FD}, // pacibsp; sub sp, sp, #48; stp x20, x19, [sp, #16]; stp x29, x30, [sp, #32]; add x29, sp, #32
			0xD65F03C0),
		// executeOverrides(for:)
		cpuOnly(0x2051E6D68, "6478a3609ed69d9915c828cfe931897da6ed4e2fd6f461b897c2683dc1e71500", 0x2053FAB34,
			[]uint32{0xD503237F, 0xD10103FF, 0xA90157F6, 0xA9024FF4, 0xA9037BFD}, // pacibsp; sub sp, sp, #64; stp x22, x21, [sp, #16]; stp x20, x19, [sp, #32]; stp x29, x30, [sp, #48]
			0xD65F03C0),
	} {
		p = append(p, c...)
	}
	return p
}

// 24B156 CoverSheetKit: the Lock Screen's large clock, -[CSProminentTimeView
// setUsesGlassMaterial:], is drawn with a glass material the CPU renderer leaves blank: the
// date showed above an empty space. On CPU the setter keeps glass off (its argument is taken
// as NO), so the clock is drawn as plain text, as the date is. The setter's first instruction
// (adrp x8, the page of its ivar offset) becomes a branch to the test, in the zero padding
// after CoverSheetKit's __TEXT (0x1B4180C58-0x1B4181000), which does the adrp from there.
const (
	lockClockSetter = 0x1B4153DE0
	lockClockTramp  = 0x1B4180C60
	lockClockPage   = 0x1EC576000 // what the setter's adrp x8 loads
)

func lockClockPatches() []codePatch {
	zeros := sha256.Sum256(make([]byte, 24))
	return []codePatch{
		{addr: lockClockSetter, expect: []uint32{adrp(lockClockSetter, 8, lockClockPage)},
			words: []uint32{branch(lockClockSetter, lockClockTramp)}},
		{addr: lockClockTramp, sum: hex.EncodeToString(zeros[:]), words: []uint32{
			adrp(lockClockTramp, 9, rendererWord), 0xB94BB529, // ldr w9,[x9,#0xBB4]
			0x37F80049, 0x2A1F03E2, // tbnz w9,31,+8; mov w2,wzr
			adrp(lockClockTramp+16, 8, lockClockPage), branch(lockClockTramp+20, lockClockSetter+4)}},
	}
}

// The same two patches for the QuartzCore of watchOS 27.2 (24S118, Watch7,1). The words this
// list replaces are kept beside the cache (restoreFile), and ikernel puts them back at load
// where the GPU's host runs (kernel/loader.cpp).
var watchCodePatches = []codePatch{
	// The window server's two (windowServerPatches below counts them).
	{addr: 0x183ACA964, expect: []uint32{0xD503237F}, words: []uint32{branch(0x183ACA964, 0x183DB7730)}},
	{addr: 0x183E08B14, words: []uint32{0xD2800000, 0xD65F03C0}},
	// NanoTimeKit: without a Metal device every face is unavailable (NTKFaceStyleIsAvailable
	// asks NTKGPUIsEnabled first), and the face gallery's loading is not written for that: a
	// bundle's default face is nil, an array is made of its options, and ClockFace ends on
	// the exception, again at each start, a few seconds apart, so the face flickers. The block
	// that loads one bundle's gallery faces (-[NTKFacesBundleArrayGalleryCollection
	// loadFaces]'s) returns at once: the gallery is empty where no face could be added
	// anyway.
	{addr: 0x1C3C03CFC, expect: []uint32{0xD503237F}, words: []uint32{0xD65F03C0}},
}

// macOS 27.2.1 (26B131, MacBookAir10,1): libsystem_malloc's xzone pointer-range reservation
// probes a fixed 40-bit address (0x7180000000 + 24 GiB), where 39-bit Android hosts map
// Bionic/linker64/stack, so fixed mach_vm_map returns KERN_NO_SPACE (3). Clearing the
// strict-abort flag lets libmalloc take its built-in fallback cleanly. Unlike
// watchCodePatches, this patch is required with and without a GPU and is never restored.
var macCodePatches = []codePatch{
	{addr: 0x181E8C00C, expect: []uint32{0x39556108}, words: []uint32{0x52800008}},
}

// visionOS 27 (Apple Vision Pro, RealityDevice14,1). An Environment's scene is placed on the
// room's floor: RealitySimulation gives its top-level entity an anchoring descriptor of a
// horizontal plane classified floor (type 9, alignment 1, classification 2), which world
// tracking resolves on a headset. Here nothing tracks the world (arkitd is off, launchd.go),
// so no floor is ever found, the entity is never anchored and RealityEnvironment's every
// request for the scene's transform fails ("The specified scene is not anchored"): the
// Environment never opens. Its descriptor becomes a world anchor (type 1, the one the system
// portal itself falls back to without tracking): `mov w1, #9` becomes `mov w1, #1`, and the
// alignment and classification a plane takes give way to the transform a world anchor takes. It is
// the identity, from the constant RealitySimulation's own world anchors read (its passthrough
// dimming entity's), moved down 1.5 m in the padding after that image: the world's origin is the
// viewer's eyes, and a floor lies under them. At the origin itself the eyes are in the ground, and
// what is near shows its unseen back.
var visionCodePatches = []codePatch{
	{addr: 0x25F272FD4,
		expect: []uint32{0x52800121, 0x943C0CEA, 0xAA1403E0, 0x52800021, 0x943C4A93, 0xAA1403E0, 0x52800041},
		words:  []uint32{0x52800021, 0x943C0CEA, 0xF0047988, 0xF9442D08, 0xAD400500, 0xAD410D02, 0xAA1403E0}},
	// fmov s4, #-1.5; mov v3.s[1], v4.s[0]; then the call the site makes. The site's word was
	// that call itself in version 1 of these patches, so no word is expected there.
	{addr: visionFloor, expect: []uint32{0, 0, 0},
		words: []uint32{0x1E3F1004, 0x6E0C0483, branch(visionFloor+8, 0x260182890)}},
	{addr: 0x25F272FF0, words: []uint32{branchLink(0x25F272FF0, visionFloor)}},
}

// Zeros between two images' text in visionOS's cache, in reach of the site above.
const visionFloor = 0x25F324F00

// iPhone Duo (iPhone19,4, V68AP). Until its hinge had sensors here (the angle and device
// state services of registry.go, the second panel), SpringBoard found no pose and one word
// of -[SBFFullyClosedDisplayContentModeResolutionPolicy shouldBeActiveForDevicePose:
// prevailingPolicy:candidatePolicy:] was replaced to call the phone always closed (ldrb w0,
// [x2, #0x40] became mov w0, #1). The pose is the hinge's now, and the patch is taken out
// of a cache that carries it: the firmware's word goes back where the replaced one is found
// (sum is of that one), and a cache never patched is left as it is.
var duoCodePatches = []codePatch{
	{addr: 0x1BB4A42D0, words: []uint32{0x39410040},
		sum: "6f048efdbe0ccddd5bae54c2cc2a016eefe51de703c28bfa80993f8e1f90c5aa"},
	x1ProviderPatch,
	// WidgetRenderer lets the widgets on screen cover three times UIScreen.mainScreen, which is
	// the cover display, and leaves a widget past that blank for good. After a fold and an unfold
	// SpringBoard shows both displays' widgets, more than that. Nine covers are three times the
	// two displays together (mov w0, #3 is the units at its start).
	{addr: 0x204098AD8, expect: []uint32{0x52800060}, words: []uint32{0x52800120}},
	x1GamutPatch(0x184327E84),
}

// CADisplayMode.colorGamut, as in iosCodePatches: both of the Duo's screens and the iPhone 18
// Pro's are P3, and the method says sRGB since CAEnableDeepFramebuffer=false (data.go). UIKit then
// finds no picture an app's catalog has for P3 alone, and one that unwraps it ends (Journal, at
// its empty list). Its choice, csel x0, x9 (P3), x8 (sRGB), ne, becomes mov x0, x9.
func x1GamutPatch(addr uint64) codePatch {
	return codePatch{addr: addr, expect: []uint32{0x9A881120}, words: []uint32{0xAA0903E0}}
}

// CMCapture's plug-in for an AppleCamera service, "/System/Library/MediaCapture/
// ISP.mediacapture" (a C string at 0x1B0C7E8A5, in the iPhone Duo's cache and the iPhone 18
// Pro's alike): these caches have Apple's plug-in of that path inside them, which dyld loads
// whatever file is there. The word "P.me" becomes "H.me": CMCapture asks for
// ISH.mediacapture, the guest provider's file (camera.go).
var x1ProviderPatch = codePatch{addr: 0x1B0C7E8C4, expect: []uint32{0x656D2E50}, words: []uint32{0x656D2E48}}

// The iPhone 18 Pro's cache (iPhone19,2 and its kin, 24B156).
var pro18CodePatches = []codePatch{x1ProviderPatch, x1GamutPatch(0x184300E90)}

// On 23G90 the shared feature table reports SwiftUI/Solarium off. UIKit then
// fills the Dock and Spotlight field with an opaque system colour. Keep the
// renderer's hardware, SDK and app opt-out checks. Setting FEATUREFLAGS_ENABLED
// for the process would also change unrelated flags, including search ranking.
const phone26CacheUUID = "c2e2878c02cb3617a42e10e6758c72a5"

var phone26CodePatches = []codePatch{
	{addr: 0x18DE6CF38, sum: "4af6048c57fcc51bcada76060773f5d634e8619c3435793cc91515292a467460",
		words: []uint32{0x52800034}}, // mov w20, #1 for the Solarium feature result
}

// 24B156 main cache UUIDs (iDroid tools/fwprep/cache.go). A family name alone cannot
// identify the code or the data referenced by a patch.
const (
	phoneCacheUUID = "2031cc2ca338374fac86d04d7e4b2b5c"
	padCacheUUID   = "a9b5c49dec3a39079f126fb734da05a1"
	// iPhone 14 Plus (iPhone14,8): the iPhone 14's code and data at the same addresses
	// (every expect and sum of codePatches holds on it), under a UUID of its own.
	plusCacheUUID = "50317d8edd1b3226985df060333cf2b0"
	// iPad Air 11-inch (M4) (iPad16,8; the cache iPad16,9 to iPad16,11 share): the 40 sites
	// at the iPad mini's addresses, 39 with the same code; PosterBoard's loads its own
	// strings, as on each cache, and the Control Center images their own UIColor slot.
	airCacheUUID = "48b8dda9d04330a9bbd228cd4fef91d8"
	// iPhone Duo (iPhone19,4), the arm64e_x1 cache of its own IPSW.
	duoCacheUUID = "fc6d6d5139133c879f9daff2afe3e936"
	// Apple Vision Pro (RealityDevice14,1), visionOS 27.
	visionCacheUUID = "d988ee54d97735d7b68a9a4ee133d0d0"
)

var patchesByCache = map[string][]codePatch{
	phone26CacheUUID:                   phone26CodePatches,
	phoneCacheUUID:                     codePatches,
	padCacheUUID:                       padCodePatches,
	plusCacheUUID:                      codePatches,
	airCacheUUID:                       airCodePatches,
	duoCacheUUID:                       duoCodePatches,
	"5d69d3ebd9643dc990f55c3e0a5d6a7b": pro18CodePatches,
	"5d2c3c24243038ad87c8de1e45cab89c": watchCodePatches,
	"c208f2eb29b03d9eba5645fd90e37b16": macCodePatches,
	visionCacheUUID:                    visionCodePatches,
}

// Caches whose own patches are CPU-only GPU disables that ikernel restores when a GPU is
// present (via idroid-restore / idroid-restore-apps).
var restoreForGPUByCache = map[string]bool{
	"5d2c3c24243038ad87c8de1e45cab89c": true,
}

const arm64eCache = "dyld_shared_cache_arm64e"

var cacheFileName = regexp.MustCompile(`^dyld_shared_cache_arm64e(_x1)?(\.[0-9]+(\.dyld[a-z]+)?)?$`)

// Numeric subcache names also load on older ikernel versions. Generated TLS
// code is mapped by the kernel but is not an original firmware cache image.
const tlsIslandSuffix = ".999.dyldtls"

func sourceCacheFile(name string) bool {
	return cacheFileName.MatchString(name) && !strings.HasSuffix(name, tlsIslandSuffix)
}

// Match ikernel's preference if both families are present.
func cacheMain(dir string) (string, error) {
	for _, name := range []string{arm64eCache, arm64eCache + "_x1"} {
		path := filepath.Join(dir, name)
		if info, err := os.Stat(path); err == nil {
			if info.Mode().IsRegular() {
				return path, nil
			}
		} else if !os.IsNotExist(err) {
			return "", err
		}
	}
	return "", fmt.Errorf("no arm64e or arm64e_x1 shared cache in %s", dir)
}

// Return the main file first, followed only by its own subcaches and sidecars.
func cacheFiles(dir string) ([]string, error) {
	main, err := cacheMain(dir)
	if err != nil {
		return nil, err
	}
	entries, err := os.ReadDir(dir)
	if err != nil {
		return nil, err
	}
	files := []string{main}
	prefix := filepath.Base(main) + "."
	for _, e := range entries {
		if !e.IsDir() && strings.HasPrefix(e.Name(), prefix) {
			files = append(files, filepath.Join(dir, e.Name()))
		}
	}
	return files, nil
}

func selectCodePatches(main string) {
	activePatches = nil
	replaced.Lock()
	replaced.uuid, replaced.words = "", map[uint64]uint32{}
	replaced.Unlock()
	f, err := os.Open(main)
	if err != nil {
		return
	}
	defer f.Close()
	uuid := make([]byte, 16)
	if _, err := f.ReadAt(uuid, 0x58); err != nil {
		return
	}
	id := fmt.Sprintf("%x", uuid)
	if p, ok := patchesByCache[id]; ok {
		activePatches = p
		if restoreForGPUByCache[id] {
			replaced.Lock()
			replaced.uuid = id
			replaced.words = map[uint64]uint32{}
			replaced.Unlock()
		}
	}
}

// What the patches of a cache with a list of its own replaced, by address: the words that
// were in this copy of the firmware, kept on the device beside the cache so that ikernel can
// put them back for a system with a GPU. They are never in this repository: the file is made
// from the user's firmware when it is prepared. A cache patched by an fwprep that kept no
// such file has none (a patch already made tells nothing of what was there), and is not
// restored: its system draws on the CPU as before, until its firmware is installed again.
//
//	uuid 5d2c3c24243038ad87c8de1e45cab89c     the cache's, from its header
//	183aca964 xxxxxxxx                        address and word, hexadecimal, one a line
const restoreFile = "idroid-restore"

var replaced struct {
	sync.Mutex
	uuid  string // "" where the cache has no list of its own: nothing is kept
	words map[uint64]uint32
}

// saveReplaced adds what this run's patches replaced to dir's restoreFile. A word the file
// already has for the cache stays: it is the firmware's.
func saveReplaced(dir string) error {
	replaced.Lock()
	defer replaced.Unlock()
	if replaced.uuid == "" || len(replaced.words) == 0 {
		return nil
	}
	path := filepath.Join(dir, restoreFile)
	words := map[uint64]uint32{}
	for a, w := range replaced.words {
		words[a] = w
	}
	if b, err := os.ReadFile(path); err == nil {
		lines := strings.Split(string(b), "\n")
		if len(lines) > 0 && lines[0] == "uuid "+replaced.uuid {
			for _, l := range lines[1:] {
				var a uint64
				var w uint32
				if n, _ := fmt.Sscanf(l, "%x %x", &a, &w); n == 2 {
					words[a] = w
				}
			}
		}
	}
	addrs := make([]uint64, 0, len(words))
	for a := range words {
		addrs = append(addrs, a)
	}
	sort.Slice(addrs, func(i, j int) bool { return addrs[i] < addrs[j] })
	var out strings.Builder
	fmt.Fprintf(&out, "uuid %s\n", replaced.uuid)
	for _, a := range addrs {
		fmt.Fprintf(&out, "%x %08x\n", a, words[a])
	}
	return writeFileAtomic(path, []byte(out.String()))
}

// A GPU that draws for the apps but not for the window server (ikernel's `--gpu-not
// backboardd`: a host that took the device under metal2vulkan's small floor, whose
// translator refuses the two-plane blends the watch's window server composites with) gets
// back only the words that are not the window server's: those of restoreFile but the first
// windowServerPatches patches' of the cache's list, in a file of the same form beside it.
const appsRestoreFile = "idroid-restore-apps"

const windowServerPatches = 2

// saveAppsRestore writes dir's appsRestoreFile from its restoreFile, where there is one for
// a cache with a list of its own.
func saveAppsRestore(dir string) error {
	b, err := os.ReadFile(filepath.Join(dir, restoreFile))
	if err != nil {
		return nil
	}
	lines := strings.Split(strings.TrimRight(string(b), "\n"), "\n")
	if !strings.HasPrefix(lines[0], "uuid ") {
		return nil
	}
	id := strings.TrimPrefix(lines[0], "uuid ")
	patches, ok := patchesByCache[id]
	if !ok || !restoreForGPUByCache[id] || len(patches) < windowServerPatches {
		return nil
	}
	server := map[uint64]bool{}
	for _, p := range patches[:windowServerPatches] {
		for i := range p.words {
			server[p.addr+uint64(i)*4] = true
		}
	}
	out := lines[0] + "\n"
	for _, l := range lines[1:] {
		var a uint64
		var w uint32
		if n, _ := fmt.Sscanf(l, "%x %x", &a, &w); n == 2 && !server[a] {
			out += l + "\n"
		}
	}
	path := filepath.Join(dir, appsRestoreFile)
	if old, err := os.ReadFile(path); err == nil && string(old) == out {
		return nil
	}
	return writeFileAtomic(path, []byte(out))
}

// saveRestoreFiles writes both files for the cache in dir, after its patches were made: a
// fresh preparation and a later run of the patches alone leave the same two.
func saveRestoreFiles(dir string) error {
	if err := saveReplaced(dir); err != nil {
		return err
	}
	return saveAppsRestore(dir)
}

var activePatches []codePatch

// applyCodePatches makes the code patches in b. The patches that are not made already
// are all checked before any is made: one that does not fit (a cache they were not made
// for) leaves the cache as it was, and the words of the ones before it as the firmware's
// for restoreFile - made half way, they would look made already on the next run, and
// their words could never be kept for ikernel to put back.
func applyCodePatches(b []byte) (int, error) {
	maps, err := plainMappings(b)
	if err != nil {
		return 0, err
	}
	type located struct {
		p   *codePatch
		off uint64
	}
	var todo []located
	done := 0
	for i := range activePatches {
		p := &activePatches[i]
		for _, m := range maps {
			if p.addr < m.addr || p.addr >= m.addr+m.size {
				continue
			}
			off := m.foff + p.addr - m.addr
			if uint64(len(b))-off < uint64(max(len(p.words), len(p.expect)))*4 {
				return 0, fmt.Errorf("patch at %#x is out of range", p.addr)
			}
			same := true
			for i, w := range p.words {
				same = same && le.Uint32(b[off+uint64(i)*4:]) == w
			}
			if !same {
				for i, w := range p.expect {
					if have := le.Uint32(b[off+uint64(i)*4:]); have != w {
						return 0, fmt.Errorf("patch at %#x: found %#x, not %#x", p.addr, have, w)
					}
				}
				if have := sha256.Sum256(b[off : off+uint64(len(p.words))*4]); p.sum != "" && hex.EncodeToString(have[:]) != p.sum {
					return 0, fmt.Errorf("patch at %#x: not the code it was made for", p.addr)
				}
				todo = append(todo, located{p, off})
			}
			done++
			break
		}
	}
	replaced.Lock()
	for _, l := range todo {
		for i, w := range l.p.words {
			if replaced.uuid != "" {
				replaced.words[l.p.addr+uint64(i)*4] = le.Uint32(b[l.off+uint64(i)*4:])
			}
			le.PutUint32(b[l.off+uint64(i)*4:], w)
		}
	}
	replaced.Unlock()
	return done, nil
}

// Options are the host-dependent parts of the preparation.
type Options struct {
	Ldar    bool // LDAPR to LDAR: for a host without RCpc
	NoPauth bool // XPACI to NOP, the stubs' BRAA to BR: for a host without PAuth
}

// HostOptions are the options for the machine fwprep runs on (the phone, when the app
// installs the firmware). Elsewhere (a Mac preparing a cache for a device) they are the
// defaults, which suit a host with every feature.
func HostOptions() Options {
	return hostOptions(runtime.GOOS, runtime.GOARCH, hostHWCap)
}

func hostOptions(goos, goarch string, hwcap func(uint64) bool) Options {
	linux := goos == "linux" || goos == "android"
	arm64 := goarch == "arm64"
	return Options{
		Ldar:    linux && arm64 && !hwcap(hwcapLRCPC),
		NoPauth: linux && arm64 && !hwcap(hwcapPACA),
	}
}

const (
	atHWCap    = 16
	atHWCap2   = 26
	hwcap2CSSC = 1 << 34 // Linux arm64 asm/hwcap.h
	hwcapLRCPC = 1 << 15
	hwcapPACA  = 1 << 30
)

// hostHWCap reports whether AT_HWCAP has bit; true where the auxiliary vector cannot be read.
func hostHWCap(bit uint64) bool {
	return hostAuxFlag(atHWCap, bit)
}

func hostAuxFlag(tag, bit uint64) bool {
	aux, err := os.ReadFile("/proc/self/auxv")
	if err != nil {
		return true
	}
	for i := 0; i+16 <= len(aux); i += 16 {
		if le.Uint64(aux[i:]) == tag {
			return le.Uint64(aux[i+8:])&bit != 0
		}
	}
	return true
}

// An install can leave these out before unpacking. The standalone cache command
// also accepts a directory that already contains them.
func discardCacheFile(name string) bool {
	if !sourceCacheFile(strings.TrimSuffix(name, filepath.Ext(name))) {
		return false
	}
	switch filepath.Ext(name) {
	case ".atlas", ".symbols", ".map":
		return true
	}
	return false
}

// prepareCache prepares the cache files in dir in place and deletes what the device has no
// use for (the symbols, the atlas).
func prepareCache(dir string, o Options, progress func(done, total int)) error {
	all, err := cacheFiles(dir)
	if err != nil {
		return err
	}
	selectCodePatches(all[0])
	var files []string
	for _, p := range all {
		if discardCacheFile(filepath.Base(p)) {
			if err := os.Remove(p); err != nil {
				return err
			}
		} else if sourceCacheFile(filepath.Base(p)) {
			files = append(files, p)
		}
	}
	// The files are independent of each other: `workers` at once.
	var done atomic.Int64
	var failure error
	var mu sync.Mutex
	next := make(chan string)
	var wg sync.WaitGroup
	for i := 0; i < workers; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for p := range next {
				err := prepareCacheFile(p, o, true)
				mu.Lock()
				if err != nil && failure == nil {
					failure = fmt.Errorf("%s: %w", filepath.Base(p), err)
				}
				n := int(done.Add(1))
				if progress != nil {
					progress(n, len(files))
				}
				mu.Unlock()
			}
		}()
	}
	for _, p := range files {
		next <- p
	}
	close(next)
	wg.Wait()
	if failure != nil {
		return failure
	}
	if strings.HasSuffix(filepath.Base(all[0]), "_x1") {
		if err := os.WriteFile(filepath.Join(dir, plainNewerFile), []byte("1\n"), 0o644); err != nil {
			return err
		}
	}
	if err := islandTLS(dir); err != nil {
		return err
	}
	return saveRestoreFiles(dir)
}

// A cache prepared before plainNewer was (Carryseed 0.8.13 and earlier) gets it when its
// device next starts (patchCache): one made on a Mac that has FEAT_PAuth_LR and FEAT_CPA
// then starts on one that has not, where its disk may be taken. plainNewer finds nothing in
// what it has been through, so the file that says it has been only saves the looking. Only
// an iPhone 18 Pro's generation (arm64e_x1) has such instructions to speak of.
const plainNewerFile = ".plain-newer"

func needsPlainNewer(dir, main string) bool {
	if !strings.HasSuffix(filepath.Base(main), "_x1") {
		return false
	}
	_, err := os.Stat(filepath.Join(dir, plainNewerFile))
	return err != nil
}

func refreshPlainNewer(dir string, files []string) error {
	var failure error
	var mu sync.Mutex
	next := make(chan string)
	var wg sync.WaitGroup
	for i := 0; i < workers; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for p := range next {
				err := mapFile(p, func(b []byte) error {
					if !strings.HasPrefix(string(b[:7]), "dyld_v1") {
						return nil
					}
					plain, err := plainMappings(b)
					for _, m := range plain {
						if m.initp&4 != 0 {
							rewriteSections(b, m, plainNewer)
						}
					}
					return err
				})
				mu.Lock()
				if err != nil && failure == nil {
					failure = fmt.Errorf("%s: %w", filepath.Base(p), err)
				}
				mu.Unlock()
			}
		}()
	}
	for _, p := range files {
		if sourceCacheFile(filepath.Base(p)) {
			next <- p
		}
	}
	close(next)
	wg.Wait()
	if failure != nil {
		return failure
	}
	return os.WriteFile(filepath.Join(dir, plainNewerFile), []byte("1\n"), 0o644)
}

// The standalone cache command knows the UUID before any worker starts. During
// install a subcache may be unpacked before the main file, so leave the small
// UUID-dependent patch list for patchCache once all files are present.
func prepareCacheFile(path string, o Options, patch bool) error {
	return mapFile(path, func(b []byte) error {
		if !strings.HasPrefix(string(b[:7]), "dyld_v1") {
			return nil
		}
		slide, err := slideMappings(b)
		if err != nil {
			return err
		}
		for _, m := range slide {
			if m.sfsize == 0 {
				continue
			}
			if _, err := applyCacheSlide(b, m); err != nil {
				return err
			}
		}
		plain, err := plainMappings(b)
		if err != nil {
			return err
		}
		for _, m := range plain {
			if m.initp&4 != 0 {
				if err := recordTLSIndex(filepath.Dir(path), b, m); err != nil {
					return err
				}
				rewriteTpidrro(b, m)
				rewriteCode(b, m, o)
			}
		}
		if patch {
			_, err = applyCodePatches(b)
		}
		return err
	})
}

// mapFile gives fn the file, mapped shared and writable: what fn changes is the file's.
// Sealed read-only cache files (e.g. macOS after sealMacSystemFiles) are made temporarily
// owner-writable and restored to their original mode once unmapped.
func mapFile(path string, fn func(b []byte) error) error {
	var restoreMode os.FileMode
	restore := false
	f, err := os.OpenFile(path, os.O_RDWR, 0)
	if err != nil && os.IsPermission(err) {
		if st, serr := os.Stat(path); serr == nil && st.Mode().Perm()&0o200 == 0 {
			if os.Chmod(path, st.Mode().Perm()|0o200) == nil {
				restoreMode = st.Mode().Perm()
				restore = true
				f, err = os.OpenFile(path, os.O_RDWR, 0)
			}
		}
	}
	if restore {
		defer os.Chmod(path, restoreMode)
	}
	if err != nil {
		return err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil || info.Size() < 0x200 {
		return err
	}
	b, err := syscall.Mmap(int(f.Fd()), 0, int(info.Size()), syscall.PROT_READ|syscall.PROT_WRITE, syscall.MAP_SHARED)
	if err != nil {
		return err
	}
	defer syscall.Munmap(b)
	return fn(b)
}

// patchCache makes the code patches alone, in a prepared cache: for a patch added since.
func patchCache(dir string) error {
	if err := islandCSSC(dir, hostAuxFlag(atHWCap2, hwcap2CSSC)); err != nil {
		return err
	}
	all, err := cacheFiles(dir)
	if err != nil {
		return err
	}
	if needsPlainNewer(dir, all[0]) {
		if err := refreshPlainNewer(dir, all); err != nil {
			return err
		}
	}
	selectCodePatches(all[0])
	if len(activePatches) == 0 {
		return islandTLS(dir)
	}
	for _, p := range all {
		if !sourceCacheFile(filepath.Base(p)) {
			continue
		}
		if err := mapFile(p, func(b []byte) error {
			if !strings.HasPrefix(string(b[:7]), "dyld_v1") {
				return nil
			}
			_, err := applyCodePatches(b)
			return err
		}); err != nil {
			return fmt.Errorf("%s: %w", filepath.Base(p), err)
		}
	}
	if err := islandTLS(dir); err != nil {
		return err
	}
	return saveRestoreFiles(dir)
}

// Version 3 adds the optional table of TLS reads outside branch range.
// Version 2 remains usable because it could only publish complete coverage.
const tlsCachePatchVersion = 3

// A watch's root prepared by an older fwprep gets the code patches added since, before a
// boot (`fwprep job`): the cache's files are patched in place, as `cache -patch-only` does,
// once for each version of the list (a patch already made is left). The Data volume is not
// touched. For existing phone roots use cache -patch-only on the OS cryptex.
const watchCachePatchVersion = "3\n" // 1: the empty face gallery; 2: appsRestoreFile; 3: independent TLS reads

func refreshWatchCachePatches(root string) error {
	if !isWatch(root) {
		return nil
	}
	dir := filepath.Join(root, "System/Library/Caches/com.apple.dyld")
	if _, err := cacheMain(dir); err != nil {
		return nil // no cache yet: an install prepares it with this list
	}
	stamp := filepath.Join(root, "System/Library/Caches/idroid/cache-patches.version")
	if b, err := os.ReadFile(stamp); err == nil && string(b) == watchCachePatchVersion {
		return nil
	}
	if err := patchCache(dir); err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(stamp), 0o755); err != nil {
		return err
	}
	return writeFileAtomic(stamp, []byte(watchCachePatchVersion))
}

// A Vision Pro's root prepared by an older fwprep gets visionCodePatches before a boot, as a
// watch's does (refreshWatchCachePatches): 1: the Environment's world anchor; 2: 1.5 m down.
const visionCachePatchVersion = "vision-3\n"

func refreshVisionCachePatches(root string) error {
	if !isVision(root) {
		return nil
	}
	dir := filepath.Join(root, "System/Library/Caches/com.apple.dyld")
	if _, err := cacheMain(dir); err != nil {
		return nil // no cache yet: an install prepares it with this list
	}
	stamp := filepath.Join(root, "System/Library/Caches/idroid/cache-patches.version")
	if b, err := os.ReadFile(stamp); err == nil && string(b) == visionCachePatchVersion {
		return nil
	}
	if err := patchCache(dir); err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(stamp), 0o755); err != nil {
		return err
	}
	return writeFileAtomic(stamp, []byte(visionCachePatchVersion))
}

// fwprep once turned CoreRE's mesh payload path off in RealityEnvironment (0.10.32 to 0.10.35:
// com.apple.re.EnableMeshPayload false), as every mesh failed on it. It shares a mesh with the
// render server through a Metal buffer over an IOSurface, which reims-vgpu now makes, and with the
// path off the meshes load but never reach the server. The value it seeded goes.
func dropVisionMeshPayload(root string) error {
	path := filepath.Join(root, "private/var/mobile/Library/Preferences/com.apple.RealityEnvironment.plist")
	raw, err := os.ReadFile(path)
	if err != nil || !isVision(root) {
		return nil
	}
	const key = "com.apple.re.EnableMeshPayload"
	prefs := map[string]any{}
	if _, err := plist.Unmarshal(raw, &prefs); err != nil || prefs[key] != false {
		return nil
	}
	delete(prefs, key)
	return writePref(path, prefs)
}

// CoreRE, under RealityKit, draws without argument buffers where kern.hv_vmm_present says virtual
// machine, and then an Environment's materials do not build ("argument encoder not supported on
// this platform") and the place is black. The GPU here is the Mac's own, which has them: the user
// default CoreRE reads for that case, com.apple.re.enableArgumentBuffersInVMs, is true for both
// users whose programs draw (mobile, and root's backboardd). Seeded once; a value the user set stays.
func defaultVisionArgumentBuffers(root string) error {
	if !isVision(root) {
		return nil
	}
	for _, home := range []string{"private/var/mobile", "private/var/root"} {
		if err := seedPref(root, home, ".GlobalPreferences", "com.apple.re.enableArgumentBuffersInVMs", true); err != nil {
			return err
		}
	}
	return nil
}

// An Apple TV's TV button opens the Apple TV app and goes to the Home Screen only when pressed
// again there, and the app's first-run welcome holds that second press, so the window's Home
// (and an agent's `key home`) never reaches the Home Screen. Settings > Remotes and Devices >
// TV Button > Home Screen sets WatchListButtonEnabled false in PineBoardServices' domain: that
// is the default here, as the button is the Mac's Home. Seeded once; a value the user set stays.
func defaultTVHomeButton(root string) error {
	if !isTV(root) || isHomeView(root) {
		return nil // a HomeView has no remote
	}
	return seedMobilePref(root, "com.apple.PineBoardServices", "WatchListButtonEnabled", false)
}

// seedMobilePref is seedPref in mobile's preferences.
func seedMobilePref(root, domain, key string, value any) error {
	return seedPref(root, "private/var/mobile", domain, key, value)
}

// seedPref sets key in a user's preferences domain when it has no value yet. A new file takes the
// owner of its folder (the user), so that cfprefsd can write it later.
func seedPref(root, home, domain, key string, value any) error {
	dir := filepath.Join(root, home, "Library/Preferences")
	path := filepath.Join(dir, domain+".plist")
	prefs := map[string]any{}
	raw, err := os.ReadFile(path)
	if err == nil {
		if _, err = plist.Unmarshal(raw, &prefs); err != nil {
			return nil // a plist cfprefsd will rewrite: leave it
		}
	} else if !os.IsNotExist(err) {
		return err
	}
	if _, ok := prefs[key]; ok {
		return nil
	}
	prefs[key] = value
	if err = os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	return writePref(path, prefs)
}

// writePref writes a preferences file with the owner of its folder.
func writePref(path string, prefs map[string]any) error {
	dir := filepath.Dir(path)
	out, err := plist.Marshal(prefs, plist.BinaryFormat)
	if err != nil {
		return err
	}
	if err = writeFileAtomic(path, out); err != nil {
		return err
	}
	if fi, err := os.Stat(dir); err == nil {
		if st, ok := fi.Sys().(*syscall.Stat_t); ok {
			_ = os.Lchown(path, int(st.Uid), int(st.Gid))
		}
	}
	return nil
}

const macCachePatchVersion = "mac-3\n" // mac-1: libmalloc fallback; mac-2: .resolve/33, umask perms, 8-bit FB, LaunchAgents prune; mac-3: independent TLS reads

func refreshMacCachePatches(root string) error {
	if !isMac(root) {
		return nil
	}
	var dir string
	for _, rel := range []string{
		"System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld",
		"System/Library/dyld",
	} {
		cand := filepath.Join(root, rel)
		if _, err := cacheMain(cand); err == nil {
			dir = cand
			break
		}
	}
	if dir == "" {
		return nil
	}
	stamp := filepath.Join(root, "System/Library/Caches/idroid/cache-patches.version")
	if b, err := os.ReadFile(stamp); err == nil && string(b) == macCachePatchVersion {
		return nil
	}
	if err := patchCache(dir); err != nil {
		return err
	}
	if err := repairMacOSData(root); err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(stamp), 0o755); err != nil {
		return err
	}
	return writeFileAtomic(stamp, []byte(macCachePatchVersion))
}

// cloneCache puts the firmware's cache files from src into dir, as clones where the file
// system has them (APFS: only the blocks the preparation changes take space), for
// prepareCache to prepare: the main file and its subcaches, not the symbols, the atlas or
// what other tools leave beside them (ipsw's .a2s).
func cloneCache(src, dir string) error {
	all, err := cacheFiles(src)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	for _, p := range all {
		if !sourceCacheFile(filepath.Base(p)) {
			continue
		}
		to := filepath.Join(dir, filepath.Base(p))
		os.Remove(to)
		if runtime.GOOS == "darwin" && exec.Command("cp", "-c", p, to).Run() == nil {
			continue
		}
		if err := copyFile(p, to); err != nil {
			return err
		}
	}
	if err := os.Remove(filepath.Join(dir, islandFile)); err != nil && !os.IsNotExist(err) {
		return err
	}
	indexes, err := filepath.Glob(filepath.Join(dir, "idroid-tsd-*"))
	if err != nil {
		return err
	}
	for _, index := range indexes {
		if err := os.Remove(index); err != nil {
			return err
		}
	}
	for _, cache := range []string{arm64eCache, arm64eCache + "_x1"} {
		for _, suffix := range []string{tlsIslandSuffix, tlsIslandSuffix + ".pending"} {
			if err := os.Remove(filepath.Join(dir, cache+suffix)); err != nil && !os.IsNotExist(err) {
				return err
			}
		}
	}
	return nil
}

func cacheCmd(args []string) error {
	fl := flag.NewFlagSet("cache", flag.ExitOnError)
	from := fl.String("from", "", "the firmware's cache directory, copied into DIR first (DIR is otherwise prepared in place)")
	patchOnly := fl.Bool("patch-only", false, "only the code patches, in a prepared DIR")
	o := HostOptions()
	fl.BoolVar(&o.Ldar, "ldar", o.Ldar, "rewrite LDAPR to LDAR, for a device without RCpc (the default on such a device)")
	fl.BoolVar(&o.NoPauth, "nopauth", o.NoPauth, "rewrite XPACI and the stubs' BRAA, for a device without PAuth (the default on such a device)")
	fl.Parse(args)
	if fl.NArg() != 1 || (*from != "" && *patchOnly) {
		usage()
	}
	dir := fl.Arg(0)
	if *patchOnly {
		return patchCache(dir)
	}
	if *from != "" {
		if err := cloneCache(*from, dir); err != nil {
			return err
		}
	}
	return prepareCache(dir, o, func(done, total int) { fmt.Printf("progress %d %d\n", done, total) })
}
