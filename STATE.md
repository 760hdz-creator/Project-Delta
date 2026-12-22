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
- Boot: XAPI init, utility drive format + reboot, saves, FMallocXbox, D3D init, UE2 package loading.

## C++ / SEH exceptions (done 2026-12-07)
UE2's loader throws and catches (e.g. "Can't resolve package name": no Entry map on the disc).
- lift.py eh_scan: FuncInfo thunks (`mov eax, FuncInfo; jmp __CxxFrameHandler 0x27995B`), unwind actions and catch
  funclets become strong seeds. A catch funclet's continuation = `mov eax, imm; ret`. Owner of a continuation = the
  function that references the thunk (f.imms), not the nearest start (bogus mid-function starts exist, e.g. 2AFB2).
  Continuations are extra flow roots of the owner and never function starts. 253 FuncInfos, 11 catches, 10 conts.
- Owner functions: `f_X` = landing-pad wrapper (noinline, X86_LANDED in x86rt.h, UCRT `_setjmp(buf, NULL)`:
  __builtin_setjmp broke when clang inlined the wrapper), body `b_f_X(c, resume)` switches to the continuation.
- Non-table `jmp reg/mem` -> x86_jmp_indirect (main.c): pad whose conts include the target and ebp == esp0 - 4 ->
  longjmp; else x86_call_indirect. CRT _JumpToContinuation = 0x2798D2.
- kernel2.c RtlRaiseException: walks fs:[0], pushes a marker node (handler EH_MARKER_VA, skipped) like NT, calls
  handlers on the real context (eh_call saves/restores GPRs). RtlUnwind: calls handlers with flags 2|4, unlinks.
  RC_EHLOG=1 logs raise/frames/continue. C++ throw type + thrown string decoded in the log.
- build.py: runtime objects now depend on recomp/include/x86rt.h + x86simd.h (stale struct layout bit us once).

## Boot progress (2026-12-06 11:20 PM)
- AvSendTVEncoderOption option 6 (AV_QUERY_AV_CAPABILITIES) -> 0x00400100 (pack 0, NTSC-M, 60 Hz). D3D caches it
  at [0x3A96EC]; mode table 0x3A6390 (12-byte entries: flags(pack|std<<8|rate), w, h, ptr). D3D SetMode 0x39F135,
  Direct3D_CreateDevice 0x397A80 (UE2 caller 0x25AED0). 0 gave "No fullscreen display modes found".
- XDK 5849 D3D starts the pusher via PFIFO CACHE1_DMA_GET (0x3244), handled in nv2a.c mmio_write.
- RC fatal-error screen = 0x1168F (`jmp $` after drawing): hooked, logs the message ([rc] fatal error screen).
- DirectSoundCreate 32A502 and DirectSoundCreateBuffer/Stream 32A549 HLE'd as DSERR_NODRIVER (temporary).
- Now: GUIContent.utx loaded, LECIntro.xmv opened, then "discread: Unable to enable XMV audio stream 0":
  XMV needs a DSOUND stream -> the DSOUND HLE is required next.
- 8gramlabs_project_delta_katarn_class_launcher.html: the user's launcher mockup (added 10:30 PM), committed.

## Title screen reached (2026-12-07 ~12:40 AM)
- RC_SHOT frame 1500 (visible run, 2nd monitor): "STAR WARS REPUBLIC COMMANDO / PRESS START", correct. (The picture behind it is a still texture. Menu_BG.xmv is the background of the menus after it.)
- DSOUND HLE (XDK 5849) in dsound.c: C wrappers mapped by tools/ds_map.py (arg counts from each wrapper's ret);
  recomp/hle.txt lists them; lift.py DSOUND_HLE = True, DSOUND_LIFT = pure helpers + 4 CRT initializers
  (table 0x42D2CC). XAudioCalculatePitch HLE'd (4096*log2(f/48000)). Stream SetFormat (ADPCM) done.
  Menu music: three 44.1 kHz PCM streams (UE2, cb 2D3198) mix at about -10 dB peak. XMV streams 48k ADPCM.
- Mixer publishes the APU sample counter at 0xFE80200C (XACT reads it directly).
- XMV video = PVIDEO overlay (D3D UpdateOverlay 3A5400.., writes 0x8700=1). gpu_vulkan.c overlay_draw(): YUY2 ->
  RGBA on CPU, blitted onto the presented surface before present (so RC_SHOT sees it). XMV GetNextFrame = 2D35C4.
- RC_MINIMIZED=1 exists but minimized windows fail Vulkan init (no swapchain): test visible on the 2nd monitor
  (dev runs default there), per the user's rule.
- Not checked yet: whether the LECIntro movie shows (it plays before Menu_BG), audio quality with a real device,
  input (press Start), RC_WAVDUMP of the movie audio.
- Next: press Start / menu navigation (XInput HLE), then the first level load. Clean THUG leftovers (menu.c cheat items,
  hle.c x86_hook 0x4CD00/0xF1D60/0x34F80 THUG hooks, hdtex), add runtime/delta.rc icon.

## Audio (next)
- AC97: GLOB_STA codec-ready and bus-master reset bits faked in nv2a.c mmio_read.
- Lifted DSOUND then spins in DirectSoundCreate (0x32A502 -> loop 0x32D433) waiting on the APU. Plan: HLE the
  DSOUND API like Underground (dsound.c), mapping every DSOUND entry point called from .text / XACTENG / XMV.
  oovpa hits (XDK 5849): DirectSoundCreate 32A502, DirectSoundDoWork 328C85, CDirectSound_DownloadEffectsImage
  327529, XAudioDownloadEffectsImage 328CAE, IDirectSound_SetI3DL2Listener 32A33C (see out/oovpa_5849.txt).

## Press Start works (2026-12-07 ~2:10 AM)
- Black-movie regression: the XDK 5849 D3D vblank ISR (0x3A2AC9) reads the video field from I/O port 0x80C0 bit 5
  into device+0x1DF8 (device = 0x3A7240, static). GetDisplayFieldStatus (0x396FB0) reports it (interlaced: 1DDC &
  0x200000), and XMV starts a movie only on an even field (0x2D3A33). The port returned 0, so movies started only if
  the first poll was early enough. main.c x86_in: port 0x80C0 bit 5 = g_vblanks & 1 (nv2a.c counts vblanks).
- Gamepad: XGetDevices 3AC03C / XGetDeviceChanges 3AC07D read XPP_DEVICE_TYPE {Current, Changed, Previous} at
  0x3AA9B4 (gamepad type, also XInputOpen's arg). hle.c x86_hook fills it from pad_mask() and flags the change once.
- RC_INPUT START at 30 s opens the menus (XInterfaceCTMenus.u); profile name keyboard and its warning render.
- Debug tools added: RC_THREADDUMP=<s> (guest stacks + host backtrace at the last yield), RC_HWWATCH=<va> (DR0 write
  watch, logs the host RIP; symbolize with llvm-nm out/delta.exe), RC_WAITDUMP=<s>,<min ms>.
- RC_MONITOR set = dev run (no focus steal). The Bash/PowerShell tools have no console: set RC_MONITOR=1
  (2nd monitor, DISPLAY2) for every test run, else the window opens on the primary monitor.
- Missed-target loop: scratchpad missloop.ps1 pattern (run, FATAL unlifted -> build.py lift lifted runtime).
- Saves: XAPI non-roamable signatures (0x18E46) key off XboxHDKey; zero made XAPI read the EEPROM into an
  uninitialized stack buffer (random key per run, every profile "damaged"). kernel.c sets a fixed XboxHDKey
  ("DeltaRecompHDKey"): never change it. RC_SIGLOG=1 traces XcSHA*/XcHMAC.
- Profile create (RC_INPUT 30:START,36:A,41:LEFT,44:LEFT,47:A,50:RIGHT,53:RIGHT,56:A, presses 0.6 s; the menus
  hitch ~430 ms so 0.15 s presses get lost) and load (30:START,36:DOWN,39:A) work: MAIN MENU renders.
  "Sign in failed" (no network) is expected.
- New Game earlier reached the Prologue load (PRO.ctm, GEO_*): then "[pb] runaway push buffer" (pusher loops 4M
  commands; nv2a.c now dumps the last 32 commands) and "per-frame buffers full: draws dropped". Next: that.
- Profiles in out/hdd_bak/* are broken test leftovers (old random keys); safe to delete later.

## Prologue runs (2026-12-07 ~7:30 AM)
- Runaway push buffer fixed: XDK 5849 D3D uses NV097_NO_OPERATION with nonzero data as a software method. PGRAPH
  traps it (ERROR interrupt, TRAPPED_ADDR 0x400704 = 0x100, TRAPPED_DATA 0x400708), the DPC (0x3A28A0 ->
  0x3A2CB0 -> 0x3A2F00, op = data & 0x1F) runs it, then writes 0x400720 = 1 and the pusher resumes. Op 0xD patches
  the return jump of a static push buffer (0x69DC50, written via the 0x80000000 mirror); running through the NOP
  made the second run loop forever. nv2a.c stalls at the NOP; kernel_service_interrupts_now() runs the ISR + DPC at
  once on the current guest thread (the driver busy-waits in RAM for push buffer space without yielding).
- kernel.c: interrupts raised before their ISR is connected stay pending (level-triggered).
- dsound.c: XACT 3D calc (0x329AAA Calculate3D, 0x328C7C GetVoiceData) was stubbed until 2026-12-16; lifted now, see the play-test fixes. MAX_STREAMS 64
  (the Prologue creates hundreds of streams; check for a leak). gpu_vulkan.c VTX_RING 256 MB (96 MB overflowed).
- New Game: RC_INPUT 30:START:0.6,46:DOWN:0.6,49:A:0.6,58:A:0.6,64:A:0.6,70:A:0.6,76:A:0.6,82:A:0.6 loads PRO.ctm;
  the intro cinematic renders (commando silhouettes on gray) and runs 200 s with no fatal.
- RC_HWWATCH now watches the address and its 0x80000000 / 0xF0000000 mirrors (DR0-2) and logs the pusher GET.
- Flip fix: XDK 5849 Swap leaves no surface in 1D8C (reads 03FFFFxx), so flips showed the last color target (a
  256x256 shadow map: gray silhouettes). gpu_vulkan.c now records PCRTC_START addresses (nv2a.c g_crtc_start) as
  front buffers and presents the one drawn last. RC_FLIPLOG=1 logs flips and targets. RC_SHOTOUT=1 saves the
  window image. The Kamino intro now renders (pod view, Kaminoans, helmet HUD boot-up).
- Next: play into gameplay (input after the intro), per-frame draw cost, unsupported texture formats 0x27/0x28.

## Gameplay at 60 fps (2026-12-07 ~10:30 AM)
- Kamino Prologue gameplay renders (hangar, squad, HUD). New Game script (deterministic):
  RC_INPUT=10:START:0.6,20:START:0.6,30:DOWN:0.6,33:A:0.6,42:A:0.6,48:A:0.6,54:A:0.6,60:A:0.6,66:A:0.6
  (START at 10 s skips the LucasArts logo; with no pad at all the logo never ends: game behavior). PRO.ctm ~70 s.
  RC_INPUTSYNC=<text>[#n] (script clock from the n-th matching file open) exists but Menu_BG opens are no marker.
- Visibility tests: NV097 GET_REPORT is 0x17D0 (0x17C8 CLEAR_REPORT_VALUE, 0x17CC ZPASS_PIXEL_COUNT_ENABLE).
  nv2a.c writes {timestamp, count = 640*480 (visible), status 0} at DMA_REPORT + (data & 0xFFFFFF). The game polled
  GetVisibilityTestResult (0x396F40) through 0x16FC54 / 0x25B4ED: ~30% CPU while reports never completed.
- D3D allocates the report pages with HighestAcceptable 0xFFFFFF (24-bit offset). MmAllocateContiguousMemoryEx
  now honors the range (memory.c mem_alloc_range), and unrestricted allocations go above 16 MB first (the kernel
  keeps low memory free): otherwise low memory filled up and D3D retried forever (3 fps, 14k failed allocs).
- Result: busy 7 ms per frame in the hangar (was 20 ms), 60 fps.
- RC_PROF=<s>: samples the main thread ~1 ms for 10 s into out/prof.txt (rip + 2 callers); aggregate with
  llvm-nm symbols ("C:/Program Files/LLVM/bin/llvm-nm.exe"). A top symbol of local__initenv = host OS (idle).
- Known: one load frame overflows the per-frame rings (draws dropped once; VTX_RING now 256 MB); 300+ DSOUND
  streams created during the level load; unsupported texture formats 0x27/0x28; "NtSetInformationFile class 19".
- Next: play further (move/shoot via RC_INPUT LUP etc.), check the unsupported formats, stream count.

## Geonosis reached (2026-12-07 ~12:30 PM)
- NOP software-method operands: D3D's clear values (1D8C / 1D90) also land in PGRAPH 0x401A88 / 0x40186C; op 9
  writes [NV + 401A88] = 40186C (seen: 0x400094 = 4, 0x400B80 = float), ops 6/7 call 401A88(40186C).
- DSOUND: ~81 XACT streams live at once in the Prologue (about 1000 releases in 6 min: no leak). MAX_STREAMS 256.
- Kamino -> gunship briefing ("The Republic's secret weapon...") -> Geo_01a.ctm loads and plays at ~55-60 fps
  (Bacta dispenser hint screen at ~7 min). Script: the New Game keys above, then LUP / RT / A presses.
- Remotes: none yet. Asked the user (PushNotification 2026-12-07) whether to create GitLab + forge (+ GitHub);
  README (with Legal, antivirus note, Contents) gets written when the repo is created.
- Next: continue through Geo_01a (dismiss hints with A), missed-target loop, unsupported texture formats 0x27/0x28.

## Black characters: FIXED (2026-12-07 5:40 AM)
- Cause: the squad is fixed-function (mode 0, 4 combiner stages, shader program 0x38421): stage 3 = mode 7
  BUMPENVMAP_LUMINANCE (stage 2 = L6V5U5 bump map, fmt 0x27). The mode was unimplemented (stage off = black) and the
  combiner does r0 = r0 * t3 -> black. Now: bump_tex() in nv2a.frag (modes 6/7; du = blue, dv = green, L = red,
  signed from the unsigned decode, 5-bit or 8-bit), matrix 0x1B28+, scale 0x1B38, offset 0x1B3C per stage
  (DrawUBO.bump / bumpl, also declared in nv2a.vert's block).
- Also added: cube maps (shader mode 3, format bit 2): get_cube() (6 faces, 128-byte aligned, own 64-entry cache),
  samplerCube bindings 6..9, tmode 5. The walls' 6-stage lighting uses a 64x64 normalization cube.
- Bump du/dv are decoded offset-binary (sign bit flipped in texel()) so bilinear filtering stays monotonic; bump_s()
  maps back linearly. Rect bump sources exist (logged once in the hangar): uv * tsz after the offset (bumpl.w = 1).
  Cube lookups are hashed once per frame (hashed_frame). Hangar busy time unchanged at ~7 ms.
- Debug: RC_DBGCOLOR=12 = stripes t1, t2, t3, v0, v1, texcoord-2 direction on draws with 5+ combiner stages.
- Capture tools: RC_CAPTURE=<frame> -> out/capture.log (+ shot_N+1 normal, shot_N+2 draw ids: R = id & 255,
  G = id >> 8); RC_DBGCOLOR=2 stage-0 texels. Hangar frame ~8700 with the New Game script. The final frame is a
  full-screen composite (draw ~#169) of an offscreen scene, so the id frame shows only that draw.

## Spot lights + texgen (2026-12-07 ~6:40 AM)
- Fixed-function spot cones (xemu vsh-ff formula: s = dir . VP + w, factor (s + L) / (M s + N); falloff L+0x40,
  direction L+0x4C; DrawUBO.lspot). The Geo_01Briefing gunship interior was near-black, now lit.
- Texgen eye linear (0x2400), object linear (0x2401), sphere map (0x2402); planes 0x840 + stage*64 + coord*16
  (DrawUBO.tplane, before lamb so unlit draws get them).
- Geo run script (reaches Geo_01a gameplay, "Use Bacta to heal" at ~6 min, busy ~5 ms):
  RC_INPUT=<New Game keys>,130:LUP:4,140:RT:1,150:LLEFT:3,160:LUP:6,175:A:0.6,190:RT:2,200:LUP:8,215:LRIGHT:3,
  225:LUP:8,330:A:0.6,345:A:0.6,360:A:0.6,375:A:0.6,400:LUP:6,420:A:0.6,440:LUP:8,460:A:0.6,480:LUP:8,500:A:0.6
  (the player ends up facing a rock wall; real navigation needs a smarter script).
- Done: class 19 no-op (9955130, not yet run in game).
- Icon (2026-12-07): the user's commando helmet art -> runtime/res/app.ico (7 sizes) + icon.png (1024), runtime/delta.rc.
- THUG leftovers removed (2026-12-07): menu cheats + draw distance, hle.c level/LOD/stream/avsync hooks. Pause menu
  checked (RC_INPUT ...,40:MENU + RC_MENUSHOT=1). hdtex.c kept (dormant, RC_HDTEX; maybe for the reskin pack).

## Published (2026-12-07)
- Remotes: origin https://gitlab.com/octagram-labs-group/Project-Delta (HTTPS: SSH to GitLab failed), forge
  git@ssh.8gramlabs.com:8gramlabs/Project-Delta.git (made with the forge API token, tea lacks write:organization),
  github https://github.com/760hdz-creator/Project-Delta. All public. Push main to all three.
- README (Contents, Legal, official-downloads note; no antivirus note until an .exe ships), docs/images screenshots.
- 8gramlabs.com card (img/delta.jpg, "In development"), forge .profile row, release-sync REPOS on the VM.
- Next: play further into Geo_01a; installer/launcher later (then add the antivirus note and release on all three).

## Level skip, map sweep, visual fixes (2026-12-07 ~7:50 AM)
- Level skip: hle.c hook on UGameEngine::LoadMap 0x124114 (recomp/hooks.txt; thiscall, arg 0 = const FURL&).
  FURL here: TCHAR = char, TArray = {Data, Num & 0x1FFFFFFF} (8 bytes): +00 Protocol, +08 Host, +10 Port, +14 Map,
  +1C Options, +24 Portal, +2C Valid. Every load logs "[level] <map>".
  RC_LEVEL=<map> replaces the first non-Entry load (New Game's PRO): use with the New Game RC_INPUT script.
  RC_LEVELBOOT=1 replaces Entry at boot (START at 10 s): fast, but no profile, and Entry-linked classes are missing:
  GEO_01C / GEO_01Briefing / CTF_* then crash in StaticConstructObject (0x284A6, null UClass+0xE0 ClassConstructor).
  System.ini LocalMap/Map are ignored on Xbox; "Entry.ctm?MENU=%s" at 0x3DA464 is the return-to-menu URL, not boot.
- tools/level_sweep.py: every map in game/LinearMaps (78 + Entry), New Game path, stops after 2 screenshots of the
  loaded map; out/sweep/summary.txt + <map>.jpg/.log.
- Fixed-function fog: RC uses FOG_GEN_MODE 2 (planar: fog plane 0x9D0 . eye position), LINEAR with the NV2A +1 bias
  (params 2.049, -1.64e-5 in GEO_01A, color 0x5E778E). nv2a.vert read the vertex fog attribute for every FF draw.
  Now: gen 0 specular alpha, 1 radial, 2 planar, 3 abs planar, 6 fog coord (DrawUBO.fogpl / fogm).
- DrawUBO had pparm before tplane while nv2a.vert has tplane first: fixed (C follows the shader). That mismatch put
  black bars at the top and bottom of the 16:9 frame (gone now: frames fill the window like the Xbox).
- Display gamma: D3D's vblank ISR (0x3A3286) writes the gamma ramp to the PRMDIO VGA DAC (0x6813C8 index, 0x6813C9
  RGB data). nv2a.c keeps g_gamma; gamma.frag applies it at present when it is not identity (RC's is identity).
- Reference: Xbox playthrough frames (YouTube "Rebelscum.com Gaming: Star Wars Republic Commando Playthrough", i.ytimg
  maxres1-3 thumbnails). RAS interior matches; Geonosis close after the fog fix.
- RC_SHOTPREFIX=<prefix> (screenshot path), RC_NULLDUMP=1 (dump esi object at a null call).
- Main surface is 720x480.

## Sweep result + bump-map fix (2026-12-07 ~10:15 AM)
- Full sweep (New Game path): all 78 maps OK. DM_Canyon froze once in its load (no frames after the .ctm open), then
  loaded fine on a rerun: intermittent, watch for it.
- Marbled armor/weapons/world: TF_R6G5B5 and TF_G8B8 come after the DXT kinds in TexFmt, so `kind >= TF_DXT1`
  treated L6V5U5 bump maps as DXT blocks. Fixed with is_dxt(). Bump matrix registers 0x1B28.. are m00 m01 m11 m10.
  RC_BUMPSCALE=0 disables the bump offset (debug); captures log "bumpN mat ...".
- Cube map in a 2D stage (06670C2D on RAS_02D..03B) now samples face +X instead of white.
- Not done: bloom/glow compared with the reference; the DM_Canyon intermittent load freeze.
- Re-check with the fixed build: DM_Canyon loaded 4/4 runs (the freeze is rare); subset re-sweep GEO_03C, GEO_05B,
  RAS_02B, RAS_04A, YYY_01B, YYY_04B, YYY_35A, CTF_Hangar all clean. Geonosis sky haze matches the reference (the YouTube
  capture is a little more saturated). The game's own bloom chain (128x128 .. 45x30 targets, fullscreen composite) runs.
- RC_INPUT right stick: RUP/RDOWN/RLEFT/RRIGHT (physical stick). Camera default is no flip now (RC_INVERTX/Y=1 invert).

## Launcher, settings, texture pack (2026-12-07 ~1:30 PM)
- installer/: Dear ImGui (D3D11) setup + launcher, Katarn HUD design converted from the HTML mockup. build:
  `python -I installer\build.py [--skip-package] --out <ABSOLUTE path>`. Test shots: RC_LAUNCHER_SHOT/TAB/SIZE/MODAL.
  README shots: deploy tab shows the user's default folder (DefaultDir ignores LOCALAPPDATA) - do not publish it.
  Labels are plain (user, 2026-12-07): Play / Display & Graphics / Controls / Texture Pack & Mods / Diagnostics &
  Updates, PLAY and INSTALL buttons, VERIFY GAME FILES, accent colors ORANGE/GREEN/YELLOW/RED. No themed nicknames;
  the visor wiper and splatter test buttons are gone.
- New runtime settings: RC_DISPLAY (monitor index), RC_BRIGHTNESS (0.5-1.5, gamma LUT; F1 menu item too).
- Camera: no longer flipped by default (THUG leftover). RC_INVERTX=1 / RC_INVERTY=1 invert.
- 60 fps: pacer stands down when FIFO + 59-61 Hz display (g_vsync_paces). Steady 60 in GEO_01A.
- Texture pack (assets/SWRC_Reskin-Remaster.7z, PC UE2 .utx): tools/texpack.py --src <7z|folder> --out <dir>
  writes DDS + index.txt (CRC32 of EVERY Xbox mip level: the game uploads level 1 because System.ini has
  TextureDetail*=Lower). hdtex.c: index.txt present -> exact CRC mode (RC_HDTEXLOG=1 logs guest CRCs).
  Packages: Xbox 145 (compact export size/offset), 156/157, PC 159 (extra index before the name). 752 textures.
  The pack's Geonosis rock is much more orange than Xbox: the pack's own art (median brightness ratio ~1.0).
- Not done: TextureDetail=Normal in System.ini (would need more of the 64 MB guest RAM; untested).

## Ultrawide / wide screens (2026-12-07 ~3:30 PM)
- lift.py: fptan -> rc_fptan(x, va) (main.c). UE2 FPerspectiveMatrix = f_00136CB1: 0x136D46 = X half-angle tan,
  0x136CC1 = Y. Every scene uses it (world 85/95.6 deg, sky, weapon 84 x=y, shadow projector 5 deg).
- gpu_vulkan.c present: RC_ASPECT "" = fill: window wider than 16:9 (4:3 if RC_WIDESCREEN=0) -> g_wide_kx (X tan *=,
  hor+), taller -> g_wide_ky (vert+). 2D vertices (clip w == 1) on the displayed surface's size are pulled back to
  the game's aspect in nv2a.vert (D.comb[0].w = factor bits); vertices at |x| >= 0.999 stay (full-screen overlays).
  RC_ASPECT=bars = old letterbox, stretch = stretch. Tested 1720x720, 2048x576 (60 fps), 1152x720, 21:9 menus.
- Limits: horizontal detail = guest width * RC_SCALE (no separate x scale; raise RC_SCALE on big ultrawides).
  Full-screen 2D (movies, fades) stretch. 0x11C40D (fov 85 scalar, maybe LOD) untouched.
- RC_TANLOG=1 logs fptan sites and a run of consecutive calls.
- User (2026-12-07): do NOT release anything; only push.

## Controller button icons + HD alpha mask (2026-12-07 ~6:00 PM)
- Every controller was already supported (pad_sdl.c, SDL3.dll + gamecontrollerdb.txt shipped by package.py; dev out/
  has no SDL3.dll, so dev runs use XInput).
- Button icons: the prompts' "@" and the menu hints draw HUDTextures.utx Icons.AButton/BButton/XButton/Ybutton/
  Blackbutton/Whitebutton (DXT5 32x32 + 16x16 level). gpu_vulkan.c knows them by CRC32 of level 0 (glyph_crcs),
  TexEntry.glyph; tex_view() returns glyph_view(g_glyph[icon]) instead. Art: tools/glyphs.py -> runtime/src/glyphs.h
  (20 icons, 64x64 RGBA, mips made at upload). hle.c pick_glyphs(): last device used on port 0 (pad or keyboard; no
  pad = keyboard) -> set; pad family from pad_sdl_style() (SDL_GetGamepadType + SDL_GetGamepadButtonLabel per face
  button, read when the pad opens). Xbox set keeps A B X Y and shows RB/LB for Black/White. RC_GLYPHS = "" auto,
  xbox, playstation, nintendo, keyboard, original (launcher Controls page "Button icons").
- HD pack full-bright characters: the Xbox squad/droid/weapon textures are DXT5 whose alpha is a glow mask (combiner
  stage 1: r0 = lerp(r0 lit, t1 unlit, t1.a)); the PC pack's images are opaque (alpha 255 / DXT1), so with the pack
  every commando was drawn unlit and full-bright. hdtex.c now keeps the guest DXT5 alpha (exact mode, guest_alpha) and,
  when the pack file is opaque (dds_opaque), hdtex_load() returns a DXT5 copy with that alpha scaled to every level
  (with_alpha; DXT1 3-colour blocks remapped). ~286 textures affected (CloneCommando07/38/40/62, droids, Geonosians,
  DC-17m arms...). Log: "[hdtex] Xbox alpha mask kept: ...".
- Same textures: the PC art is ~2x darker than the Xbox art (CloneCommando40 mean 55 vs 112; the PC renderer
  brightens it). HdTex.gain = Xbox / pack mean brightness (guest level vs the pack level of the same size), used when
  outside 0.8..1.25 (clamped 0.5..3): with_alpha() scales the colour endpoints. Log shows "brightness xN".
- README comparisons: RC_SHOTAB=1 + RC_SHOT=600 + RC_SHOTRANGE: frame N with the pack, N+1 without (same moment).
- The PS2 "double DXT5 alpha" step in create_hd (Project Underground packs) now runs only in picture mode
  (hdtex_exact()); Delta's PC pack alpha is 0-255 already.

## Volume, no console, intro audio findings (2026-12-07 ~7:15 PM)
- Master volume RC_VOLUME 0..100 (default 70, gain (v/100)^2 = -6 dB): dsound.c output stage, F1 menu item,
  launcher "Display & Sound" tab (Volume card under DISPLAY). Mix trims RC_MIXSFX/VOICE/MUSIC now default 0 (were
  THUG's -4/+3/+4). GEO_04A gameplay: median RMS -22.1 -> -31.2 dBFS, peak 0.99 -> 0.44 (limiter no longer hit).
- tools/build.py: dev builds (out/delta.exe) are GUI subsystem too, no console window; logs still reach the
  redirected stderr (gm.ps1 / audiotest.ps1 logs OK). Player builds (rc_build.py) already were.
- Intro movie audio choppy (pre-existing): LECIntro.xmv = 11 s, 3 stereo Xbox ADPCM tracks (5.1), played as 3 PCM
  44.1 kHz streams (cb 002D3198, 2 packets). The run takes ~17 s; the player calls Process only every 400-900 ms
  with 30-85 ms of audio, so each stream runs dry (RC_AVSYNCLOG=1 logs "Process ... queued" / "ran dry").
  Profile (RC_PROF): the host thread is mostly idle in sched_run, i.e. every guest thread waits; not CPU-bound.
  Tried and reverted (no effect): completing movie packets 200 ms early; polling stream completions from the DPC
  thread. Cause found 2026-12-16: the movie ran at half speed, see "HD movies" at the end.
- Open: "level audio before the main menu" (no non-movie stream is audible during the intro in a no-input boot;
  the 48 kHz stream 01090FA0 that starts at the end of the intro is the menu music); laser sound quality.

## AI upscale pack: REMOVED (2026-12-16)
- tools/upscale_pack.py, its launcher card and its output are gone; replaced by tools/hdtex (last section).

## Weapon sounds silent: streams routed into mix-in buffers (2026-12-07 ~9:45 PM)
- XACT plays shots/impacts/3D sounds as mono streams with IDirectSoundStream_SetOutputBuffer (0x329440) into a
  mix-in buffer that carries the volume and 3D bins. The HLE ignored the routing: the stream's own bins (submix
  only, >= 10) downmix to nothing -> -100 dB. Now Stream.outbuf: mixed at the buffer's levels x stream volume.
  GEO_04A firing: RMS during bursts 0.06 -> 0.10-0.19, peaks 0.26 -> 0.5-0.8; background 0.01.


## Open (2026-12-07 ~10:50 PM)
- Intro movie audio choppy: FIXED 2026-12-16, see "HD movies" at the end.
- User reports stutter in gameplay; not profiled yet.
- User heard level audio before the main menu; not reproduced, asked when.
- Weapon sounds fixed (a944c93); user has not confirmed by ear yet.

## Project Delta HD textures (2026-12-16)
- tools/hdtex/make_pack.py (core: upscale.py), same method as Project Gauntlet: average of 4xTextureDAT2_otf and
  RealESRGAN_x4plus, Lanczos alpha, low-frequency colour match, cap 2048, texconv -dx9 -sepalpha. Needs PyTorch, so it
  runs from the command line, not the launcher. Resumable (<out>.work). 1788 textures, 5944 index lines, 2.8 GB, about
  75 min. Dev pack: out/texturepacks/hd. LOCAL ONLY: never publish a pack, only the tools.
- Padding: DAT2 draws worm patterns over a whole texture when its border repeats the edge texels. Non-wrapping
  textures are padded with a mirror ("reflect").
- Uncompressed package textures are linear; the guest uploads them swizzled, so the index has the CRC of the swizzled
  bytes. Only the skies, fighter and terrain layers of that format are included.
- The old skip rule startswith("hud") also skipped HudArms* (first-person weapons and arms); they are included now.
- Skipped: normal/bump/env/spec maps (upscaled normal maps made lit floors black) and the controller button icons.
- Launcher: "Project Delta HD textures" card, folder field + switch (RC_HDTEX).
- Tested at RC_SCALE=4: PRO, GEO_01A, RAS_01A, YYY_01B, no fatals, HUD/fonts/characters/weapons right. YYY_01B holds
  60.0 fps with and without the pack (worst frame about 20 ms). RC_SHOT runs show ~36 fps: that is the dump itself.
- The other maps and multiplayer have not been looked at with the pack. tools/package.py was not run after its edit.

## Fixed: Kamino corridor lighting flicker (2026-12-16)
- Floor, walls and console went black for single frames in PRO. Cause: rts[] had 16 slots and evicted by last DRAW. The
  scene has 15 character shadow textures (128x128, multiplied over the surfaces, blend 306/300) plus 12 screen buffers, and
  the game redraws one shadow a frame, so shadows in use were dropped and came back black (each about 140 times).
- Fix in gpu_vulkan.c: MAX_RTS 64, sampling counts as use, and a surface whose guest memory changed since it was drawn is
  dropped (rt_overwritten; logged; has not triggered in a test yet). Corridor frames 5968-6018: no jumps, was about 40.
- Debug: RC_DRAWLOG=N RC_DRAWLOGN=count logs count frames, with a hash and mean of every vertex attribute per draw. A
  screenshot's number is one higher than the logged frame's.

## Graphics settings from Project Gauntlet (started 2026-12-16)
Plan agreed with the user: batch 1 filters, 2 MSAA / enhanced lighting / fog / HDR / field of view, 3 FSR 3 / DLSS / frame
generation / motion blur / Reflex (needs motion vectors), 4 ray and path tracing, materials, water. Then HD movies (8 XMV
files in game/Movies, not Bink).
- Batch 1 DONE: RC_UPSCALE (1-3 FSR 1, 8-10 NIS, Gauntlet's numbers), RC_SHARPEN, RC_CRT, RC_CONTRAST, RC_COLOR, RC_MOOD,
  RC_GPU=<part of the name>, Quality presets. gpu_vulkan.c picture_read / scale_wanted / picture_pass; shaders easu, nis,
  picture.frag. The passes cover the whole picture, HUD included, at the size shown.
- g_scale is a float now: guest to host pixels only through HP(). Upscaling draws (lines shown / ratio); RC_SCALE is ignored.
- menu.c: choices[] = a row that is a list of values for one variable; rc_setting() changes the environment, saves and
  bumps g_set_gen, readers compare it. The launcher (ui.cpp g_graphics, g_picture, kPresets) has the same lists.
- RC_SETSEQ=<frame>:<key>=<value>,... changes settings during a run (debug), RC_SHOTOUT=1 shoots the window's picture.
- Fixed: the 720x480 surface was shown 2:1 (12.5% too wide, thin bars in a 16:9 window); 720 now counts as 640.
- Tested: YYY_01B with every setting in one run, GEO_01A menu and settings.ini; 60 fps, no fatals. RC_GPU with a second
  card: not tested (one card here).
- Batch 2 DONE: RC_FOV, RC_HDR / RC_HDRWHITE / RC_HDRHL, RC_FX (lighting + bloom), RC_FOG=1..2, RC_MSAA=2/4/8.
  - The scene ends (fx_watch) when the game samples it into another surface (its own glow) or draws the first flat blended
    quad over it. fx_apply runs there; the HUD comes after it.
  - The game clears the depth buffer before the weapon. fx_merge_depth keeps the world's depth across it; before that, all
    depth effects (ambient occlusion too) saw only the weapon in first person.
  - Units: standing eye height 147, a commando about 180, near plane 10, depth = 1.00015 - 10 / w.
  - fx_light.h: lights are the glowing sprites (quads, no depth write). Blend one / one = glow; one / one minus colour is
    also dust and smoke, so it counts only if the texture has hot parts. The level's own lights are baked.
  - MSAA: the scene goes to multisampled images, resolved into the surface at every end of rendering (begin_rendering,
    ms_start). The game clears with one screen buffer bound and draws into another with the same depth: the stencil must
    survive that switch, or the sky covers the level.
  - Debug: RC_FXDEBUG=3 light, 4 bloom, 5 fog, 6 height (red under the eye, green over, 500 = full), 7 logs every sprite;
    RC_FXLIGHT, RC_FXBLOOM, RC_FOGHAZE, RC_FOGMIST in percent; RC_DRAWLOG also lists the passes.
  - Tested: GEO_01A, RAS_01A, PRO with validation, 0 errors. Not tested: a real HDR screen, split screen with lighting or
    fog (they stay off there), HUD markers at a wide field of view.
- Batch 3 DONE (2026-12-16): RC_BLUR, RC_UPSCALE 4-7 (FSR 3), 11-15 (DLAA, DLSS), RC_REFLEX, RC_FG (1 AMD, 4 NVIDIA).
  - fx_motion.h: each draw is paired with its twin of the last frame; the camera's move is a vote of the draws whose
    vertices did not change. Animated characters are no witnesses. Several equal draws vote in drawing order: without that,
    close-ups on Kamino had no vectors at all (RC_MOLOG=1 logs why a frame starts again).
  - Two surface sets: the scene at the small size, everything after it at full size (rt_set, up_switch).
  - fx_fg.h: the picture without HUD is taken at the first draw that does not read another surface, following the game's
    copies (scene, glow, back buffer). AMD needs three more queues and gets its own swap chain; dev_idle() must be used in
    place of vkDeviceWaitIdle. Image counts are asked first: AMD's and NVIDIA's swap chain functions fill nothing otherwise.
  - AMD's library stops for 5 frames after a cut: a run with RC_SHOT on every frame shows copies, not made-up frames.
    RC_FGSHOT=<first>,<last>,<step> dumps them. RC_FGVIEW=2 = the picture without HUD.
  - sl_up.cpp: NVIDIA Streamline from <game>\nvidia (tools/nvget.py, hash-checked). DLSS frame generation is loaded only if
    RC_FG=4 at start.
  - Validation errors left come from AMD's and NVIDIA's libraries (privateData, pDynamicStates-00749, 00067), and probably
    09600 too (seen only with DLSS running; the image handle was not matched).
  - Tested: GEO_01A and PRO, live switching, the in-game menu, the packaged kit builds. NOT seen: a frame made by NVIDIA's
    frame generation (only in the active window; test windows are not), HDR with upscaling, split screen, other maps.
- Batch 4 DONE (2026-12-16): RC_FX=2 ray traced, 3 path traced; RC_PBR materials, RC_SMOOTH smooth characters, RC_RIM hero light.
  - fx_rt.h: the rays' scene is built from the ring buffers each frame (one geometry per draw, the draw's matrix as its
    transform), about 1 ms; rays and smoothing about 2 to 4 ms at 1440 lines. rt.comp casts, rtdn.comp smooths. No external
    denoiser. fx_vp.h runs vertex programs on the CPU for four points to get the place of those draws.
  - Left out of the rays: the weapon (own lens), the sky (all between the first and the last of the frame's flat quads with
    depth function ALWAYS: two on GEO_01A, six on YYY_06C), all that is off screen. The game's own projected shadows stay; the rays add no sun shadow, it would be there twice.
  - Check after any change there: RC_RTLOG=1 (camera rays against the depth buffer, 99 to 100 % within 1 %), RC_FXDEBUG=11
    shows it, 3 the light, 12 the openness. RC_NORT=1 = a card without ray queries. RC_RTGI, RC_RTAO in percent.
  - Materials, smooth characters and hero light are in the game's own shader (nv2a.frag FX, a specialization constant; 0 =
    compiled as before) with the real normals and the game's lights. fx_kind() decides per draw.
  - No water reflections (Gauntlet has them): by the maps' object tables only multiplayer Detention (two FluidSurfaceInfo) and
    Hanging Garden (MP_Puddle) have water surfaces, and multiplayer is split screen, where lighting effects are off.
  - New shader pipelines (FX bits) are built on the thread; the plain shader draws until they are ready, so that no new effect
    stops the game. Before, each first use cost up to 0.9 s.
  - The white picture on PRO around frame 4560 is the game's own fade between cockpit and hangar.
  - Tested: GEO_01A and PRO, validation, all settings on together, with FSR 3 and a turning camera. Not tested: other maps,
    split screen, cards other than this one.

## HD movies, and movies at half speed FIXED (2026-12-16)
- tools/hdtex/movies.py makes one .gtm per XMV (format in its docstring: JPEG pictures and their times). runtime/src/hdmovie.c
  decodes ahead on a thread. The hook on 0x2D4715 (a decoded picture goes to a surface) gives file, time and surface; the
  overlay and the texture path then show the picture of that time. RC_HDMOVIES=<folder> or 0, RC_HDMLOG=1.
- Our set is in out/movies, next to delta.exe, where the game finds it by itself (3.3 GB, ignored by git, never published). LECIntro was made with the slower BHI model.
- The extras (main menu, EXTRAS): 469 of 469 recorded pictures of ExtrasAsh were the same picture as
  the game's. The picture's time is decoder+0xE4 alone; adding the sound correction at +0xC8 put it one or two behind. All
  five extras play and show their HD pictures, checked for the first 17 to 22 s. In ExtrasInterview the game's own picture
  trails its clock by one after a late-picture skip near 1.1 s, so the HD picture, which follows the clock, is 1/30 s early. The intro, the
  trailer and the extras use the overlay, the menus' background uses the texture path.
- Menu_BG plays behind the menus after the title (profiles, main menu, extras list), as a 256x256 ARGB texture. It was black
  until 2026-12-16, HD or not: the game copies each picture from the decoder's surface to the texture with D3D CopyRects
  (0x395FA0), and nv2a.c ignored every method of the 2D engine. blit_method() in nv2a.c now does these copies (subchannel 3
  surfaces, subchannel 2 image blit, SRCCOPY only) and tells hdmovie_copied() which picture went where. Each kind of copy is
  logged once as [blit]. A source that was rendered is skipped, because its picture is not in guest memory. Other copies seen:
  one 640x480 at boot; none in GEO_01A.
  Checked: own and HD picture side by side (difference about 3 of 255), the loop, an extras movie and back, GEO_01A.
- Pressing a button in an extras movie crashed: a native script function was never lifted. The name + function tables in .data
  (0x42F8xx to 0x4330xx: name, function, 0) list 724 of them; the 27 that were missing are in recomp/seeds_extra.txt now.
- Every movie ran at half speed, which starved its sound. Three causes, all ours:
  1. The D3D DPC runs our pusher, and a flip waits there for the display. Two vertical blanks in one wait became one
     interrupt, so the game counted every second one (0x3A9028). nv2a_vblank now keeps the late one and raises it when the
     DPC writes PMC_INTR_EN (0x140). Not at the acknowledgement: the ISR repeats that until the flag is clear.
  2. An interrupt that came while PMC_INTR_EN was 0 was lost. It is raised when 0x140 is written again. Before, the intro
     sometimes never started, because XMV waits for an even field.
  3. XMEDIAPACKET +16 is a union (pContext or hCompletionEvent); the context was read from +24. XMV passes each packet's time
     there, got stack garbage, and sometimes waited for ever in the middle of a movie.
- Check: RC_VBLOG=1 (blanks raised and counted, must stay within a few), RC_XMVLOG=1 (movie time against real time). Eight
  intro runs in a row played to the end. Levels: 4195 of 4200 counted at 60 fps.
- A screenshot takes up to 0.9 s at scale 3 and disturbs a movie: use RC_SHOT=999999 in movie tests.

## Play-test fixes (2026-12-16)
Played at 4K, scale 6, RC_FX=3, RC_PBR, RC_SMOOTH, RC_FG=4. Reported: faces without eyes, grainy armour, flicker, ghosting, uneven and choppy sound.
- Faces and armour: the made-up relief (nv2a.frag fx_relief) took its height from single texels of the HD textures. It reads a
  blurred level now, and is weaker on figures.
- Flicker: the lights made from glowing sprites (fx_light.h) jumped from frame to frame. Last frame's lights are carried into this
  frame's view (fxl_carry) and large ones change slowly. post.frag lifts bright things less (holograms went white).
  Changing pixels, mean: GEO_01A 2.49 to 2.02 % (effects off 0.90), GEO_03A 5.94 to 4.83 % (off 4.80). GEO_01A still has one
  brightness step near frame 3313 that is larger than without effects (7.1 against 4.5 of 255).
- Ghosting: frame generation guessed the HUD from the picture with and without it. The visor is see-through: dark doubles, and torn
  figures behind it. The HUD is a layer of its own now (fx_fg.h): HUD draws keep their coverage in the surface's alpha (PipeKey.fx
  FX_HUD_*), fg_ui = with - (1 - coverage) * without. AMD: the frame is made without HUD, fg_over() lays it on top. NVIDIA: gets the
  layer (kBufferTypeUIColorAndAlpha). RC_FGVIEW=3 shows it. AMD's frames were looked at; NVIDIA's accepted the layer without an
  error, but its frames were not seen.
  The game's order after the scene: scene and glow to the back buffer, HUD layer into the cleared first surface, helmet (opaque, then
  additive), the HUD layer (premultiplied). A surface the game clears leaves the chain (fg_cleared).
- Sound: every placed sound played at full level from the middle. The library's own 3D calculator is lifted (lift.py DSOUND_LIFT,
  table of functions at 0x345804), and dsound.c applies Set3DVoiceData / Use3DVoiceData: distance, cone, front and back, doppler,
  direction (level only, no head filters). Stream SetPitch works. Volume changes are ramped over a block.
  "[dsound] n gaps in streams" in the log = the game fed a stream too late. None at 32 fps and up; RC_FPS=30 had 3 while loading.
  The recorded mix has no clicks, no clipping. Still without effect: SetFilter, SetEG, SetLFO, reverb.
- Freeze, sound gone too: D3D waits at 0x39A850 until register 0x400B10 and the fence number in memory agree. Subchannel 5 method 0x310
  writes that register; nv2a.c ignored it. Only when the push buffer gets full, so now and then (about 2 of 16 runs, more at low
  frame rates). Checked: 530,000 fences in PRO, GEO_01A, GEO_03A, none differ. The wait itself did not come up again in 7 runs.
- The freeze came back once after that: the register was only half of it. The interrupt level (irql) is global in kernel.c. The DPC
  thread could lose its time slice in the middle of a DPC, the game's thread then ran at level 2, its software-method trap
  (pb_trapped) got no interrupt service, and D3D waited in memory at 0x39AA30, a loop that never yields. Now sched_maybe_yield does
  not switch at level 2 or above (100 ms at most), and the lifter puts a yield in both fence loops (lift.py spin_loop).
  Checked by forcing a switch at every chance inside DPCs: frozen after 13 s before, 120 s without a freeze with the yields alone.
  Then 3 normal runs of GEO_01A over 130 s each.
- "[watchdog]" in the log: a guest thread ran for 5 s without a pause. It prints the pusher, the fence, the interrupts and the
  host addresses (sched.c, nv2a_hang_dump). A freeze that RC_THREADDUMP cannot show, because the scheduler itself is stuck.
- Menu music went on under an extras movie and played twice afterwards: XACT stops a track with FlushEx flags 5 (async + release) and
  waits for "release done" (0x80000) in the stream's GetStatus, which only ever said "ready". dsound.c reports all bits of the
  library's own GetStatus (0x32C40B) now and fades the stream out over one block. Any music stopped that way was affected.
- RC_THREADDUMP=60 in test runs finds such a freeze: symbolize the host addresses with llvm-symbolizer (base 0x140000000).
- Frame rate at these settings in GEO_03A: 32 to 45 fps with a view full of figures, 60 otherwise (RTX 4080 SUPER).

## Mouse look and mouse buttons (2026-12-21), committed, NOT hand-tested
User request: PC-shooter mouse aim in every recomp (done first in Blacklist 360 v0.1.5). Delta had no mouse at all.
- runtime/src/mouse.c. Look is direct: each XInputGetState poll on port 0 (hle.c fill_state -> mouse_poll) adds the raw
  counts to the player controller's Rotation (FRotator ints, 65536 = 360 deg; pitch + = up). No stick curve, no
  XBoxPlayerInput joystick acceleration, no top speed. 0.032 deg/count x RC_MOUSESENS (same scale as Blacklist).
  Pitch clamped to the stick's limits, measured: +18000 up, -16384 down (the game does not clamp a written pitch).
  The pad's right stick still turns (JoyU/JoyV -> aMouseX/aMouseY Speed 600 in DefaultCtrl.ini; full stick ~46000
  units/s).
- Reflection (no symbols): GObjObjects = TArray at 0x43DD4C (28235 objects in GEO_01A; count is 29 bits + flags),
  UObject +4 index, +0x20 FNameEntry * (text +0xC), +0x24 class; UField super +0x30, next +0x28; UStruct children
  +0x3C; UProperty offset = high 16 bits of +0x38. Found at run time (mouse.c find_layout: Actor's super is Object,
  Actor.Rotation = Location + 12) and logged "[mouse] layout". Player = the PlayerController subclass object with
  Player != 0 (GEO_01A: CTPlayer, Rotation +0x144, Pawn +0x284, Player +0x374, Level +0x94, LevelInfo.Pauser +0x3A8).
  Re-found when the object leaves GObjObjects or changes class (level change).
- Off while Level.Pauser != 0 (game's pause menu and hint popups pause), while our F1 menu is open, and with no Pawn.
  Non-pausing game UI (LEVELBOOT's profile-name keyboard) does NOT stop it.
- Raw input in gpu_vulkan.c wndproc -> mouse_wndproc: cursor hidden and clipped while focused (fullscreen at once,
  windowed after a click in the window; that click is eaten), released on focus loss / F1 menu (100 ms timer).
  Never captured with RC_INPUT or RC_HEADLESS (scripted runs). Buttons: left RT (fire), right R3 (zoom, "fov 0"),
  middle B (alt fire), wheel steps the D-pad weapon slots 1 2 3 5. Extra keys (hle.c): Space Y (jump), R X (reload),
  Ctrl L3 (duck).
- Settings: F1 menu rows Mouse look / Mouse sensitivity (0.25-5) / Mouse up/down (RC_MOUSELOOK, RC_MOUSESENS,
  RC_INVERTMOUSE); launcher Controls tab: Mouse look + Invert mouse switches and the key list (compile-checked only;
  the no-payload build overwrote dist/ProjectDelta-Setup-0.1.0.exe).
- Verified (GEO_01A, RC_LEVELBOOT, RC_MOUSE_TEST="cx,cy,first,last[;...]" counts/s in guest seconds, RC_MOUSELOG=1):
  yaw = counts x 5.825 exactly (3200 counts/s x 2 s -> 37288 units), view renders turned and pitched (out/mouse shots),
  pitch stops at the limit, F1 menu open = no turn. Recipe: RC_INPUT="10:START:0.6,20:START:0.6,30:A:0.6,34:START:0.6,
  54:A:0.6,57:A:0.6" (A dismisses the bacta hint that pauses at ~51 s), gameplay from ~55 s.
- Not tested: a real mouse by hand, mouse buttons, wheel weapon steps, windowed capture, other maps, level change,
  death/respawn, turrets, sniper zoom sensitivity, co-op (port 1 never gets the mouse).
