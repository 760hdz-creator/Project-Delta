# Project Delta: STATE

Static recomp of Star Wars: Republic Commando (Xbox OG, USA) to a native PC build.
Sibling of Project Underground (G:\Project Underground): its x86->C lifter, runtime, DSOUND mixer and
native Vulkan renderer are the base.

## Decisions (2026-12-06)
- Renderer: native Vulkan (user request), same design as Underground. No D3D11, no DXVK.
- Toolchain: llvm-mingw via tools/bootstrap.py, no Visual Studio.
- Source: assets/Star Wars - Republic Commando (USA)/*.xiso.iso. Not committed.
  Extracted with tools/extract_xiso.py into extracted/; game/ = junction to extracted/.
- Env-var prefix: RC_ (not UG_).

## Inputs (verified)
- Default.xbe: XDK 5849 (XAPILIB XBOXKRNL XMV LIBCP LIBC XACTENG D3DX8 XGRAPHC DSOUND XVOICE VOICMAIL XONLINES D3D8LTCG).
  base 0x10000, image size 0x4F13C0, entry 0x19A11, kernel thunk 0x3B35A0, stack 0x40000, TLS dir 0x3B3AB4,
  PE path C:\CT\BuildTemp\XboxShipping\XBoxLaunch.exe. 146 kernel imports.
- No PDB/map on the disc. Engine: Unreal Engine 2 (System/*.u packages, .int files).
- Sections: .text (0x2C19F4), XMV, XACTENG, D3DX, XGRPH, DSOUND, WMADEC, XNET, XONLINE, D3D, XPP, .rdata, .data,
  DOLBY, .data1, XON_RD, $$XTIMAGE, $$XSIMAGE, .XTLID.
- Other XBEs on disc: dashupdate.xbe, downloader.xbe, update.xbe (ignore). ct_dsp_image.bin = DSP image.

## Pre-boot checks (to do before first run)
1. Kernel import diff vs Underground kernel.c/kernel2.c.
2. SEH: UE2 guard/unguard + C++ throw via fs:[0] chain (RtlRaiseException 302, RtlUnwind 312?).
3. TLS setup per thread (Underground may not use TLS); stack 0x40000.
4. D3D8LTCG: D3D inlined; check hle.txt/hooks.txt for D3D-address hooks.
5. oovpa_scan for XDK 5849 XInput/DSOUND; XACT entry points into DSOUND.
6. XMV movies: overlay (PVIDEO) vs push buffer.
7. XONLINE/XNET fail cleanly as no network.

## Done (2026-12-06)
- Ported from Underground: recomp/lift.py, recomp/include, runtime (src, shaders, kernel, oracle, test), tools subset,
  third_party (Vulkan headers + volk). Renamed UG_ -> RC_, ug_ -> rc_, exe out/delta.exe.
- Lifter: cmp<pred>ss/ps, ldmxcsr/stmxcsr, movmskps, MMX pcmpeqd/pmovmskb; cvtss2si/cvtps2pi honour MXCSR RC
  (x86_cvtf2i_mx). .data1 and XON_RD are data. First lift: 18598 functions, 97.7% .text, ~259 unimpl sites (all
  data decoded as code: gs: adds, enter).
- HEAP_BASE 0x510000 (image ends 0x5013C0).
- VR region 0x10000000-0x70000000 (rt.h, memory.c mem_reserve): MEM_RESERVE-only NtAllocateVirtualMemory goes there
  (UE2 FMallocXbox at 0x452DA0 reserves 64 MB, pool init 0x3B272). MEM_DECOMMIT zeroes the range.
- kernel2.c: the 18 missing exports (FscSetCacheSize, MmAllocate/FreeSystemMemory, Mm{Create,Delete}KernelStack,
  NtDuplicateObject, RtlCompareString, RtlAnsi<->Unicode, Io* raw requests fail as "no device", ...); fs.c NtDeleteFile.
- XInput HLE remapped to XDK 5849 VAs (hle.txt). XGetDevices-style 3AC03C and XGetDeviceChanges 3AC07D hooked (log only).
- THUG cheat unlock removed from XInputGetState. menu.c still has THUG cheat items (career ptr 0x2FCD68): remove.
- Boot: XAPI init, utility drive format + reboot, saves, FMallocXbox, D3D init. Then UE2 throws C++ exception
  "Can't resolve package name" (normal control flow in UE2's loader): needs SEH / C++ EH dispatch (in progress).
