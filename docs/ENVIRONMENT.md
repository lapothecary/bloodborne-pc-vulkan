# Environment variables

Every `BB_*` variable the port reads, by kind. Made by `scripts/env_vars.py --doc` from
`gpu/shim/bb_env_vars.def`; edit that list, not this file. The game prints the variables set
at its start (`Environment:` in the log) and warns about `BB_*` names it does not know.

`=1: ...` / `=0: ...` / `=N: ...` say what that value does; `set: ...` means any value
turns it on (even `0`).

## Settings (133)

What players and the launchers set. The menu, bbport.ini and the launcher write most of them; set one by hand to override them.

| Variable | What it does |
|---|---|
| `BB_ANISO` | =N: anisotropic filtering of scene textures (default 16) |
| `BB_AO_ALGO` | =0..3: ambient occlusion algorithm (0=Off, 1=Default, 2=XeGTAO, 3=VBAO, 4=RTAO) |
| `BB_ASYNC_PIPELINES` | =0: new pipelines of passes drawn every frame compiled at once instead of skipping a draw for a frame or two |
| `BB_AUDIO_MODE` | =stereo/hrtf/surround: 7.1 audio output mode (default stereo; hrtf = 48 kHz KEMAR binaural for headphones) |
| `BB_AUTO_RENDER_RES` | =1: render resolution picked from the measured frame rate |
| `BB_BBSC` | =1: seamless co-op (BBSC), the launcher's co-op switch |
| `BB_BBSC_LOCAL_SERVER` | =1 / auto (default) / 0: the BBSC game server on this PC (scripts/bbsc_gameserver) |
| `BB_BG_FPS_LIMIT` | =N (0=off, 15..5000): background FPS limit when unfocused or minimized |
| `BB_BOOT_BAKE` | =0: skip blocking shader precompilation on the Bloodborne boot logo when cache is cold/outdated |
| `BB_BOOT_SPLASH` | =0: disable official sce_sys/pic1.png PS4 boot splash screen |
| `BB_BUTTON_PROMPTS` | =0: the game's PlayStation button icons always |
| `BB_CAMERA_DISTANCE` | =25..250: live gameplay camera arm distance in percent (default 100) |
| `BB_CAMERA_FOLLOW` | =original/balanced/locked: gameplay camera follow physics mode |
| `BB_CAMERA_FOV` | =30..90: live gameplay vertical field of view in degrees (default 43) |
| `BB_COMMUNITY_SERVER` | URL of the online pool server (default: the community server) |
| `BB_CONFIG` | =path: the controls file (default bbport.ini) |
| `BB_CONTACT_SHADOWS` | =1 / 0: contact micro-shadows & 12-tap Vogel PCF |
| `BB_CONTENT_SKU` | =full / ...: the content profile run.py prepares |
| `BB_COOP_LIGHT_INTENSITY` | =N (0..300): co-op phantom light intensity percent |
| `BB_COOP_MODE` | =host / join: Yharnam Together co-op session role override |
| `BB_CURSOR` | =0: the system's mouse cursor instead of the port's |
| `BB_DECK_DESKTOP_INPUT` | =1: keep keyboard and mouse on a Steam Deck in game mode |
| `BB_DISPLAY` | =N: the monitor to open the window on |
| `BB_DISTANT_CHARACTERS` | =0 / 1: distant on-screen character animation rate (0=Default every-2nd-frame, 1=Smooth every-frame in solo) |
| `BB_DLSS` | =0: no DLSS even on NVIDIA RTX |
| `BB_DLSS_MIP_OFFSET` | =auto/-2..0: alias for BB_UPSCALER_MIP_BIAS |
| `BB_DMEM_EXTRA_MB` | =N (0-2048, default 1024): direct memory beyond the PS4's for the port's extras |
| `BB_DMEM_MB` | =N: the game's direct memory size in MiB (PS4: 5056; raised for high resolutions and large heaps) |
| `BB_DREAM_FIRE` | =default/off/on (or 0..2): visual-only Hunter's Dream Workshop fire override without mutating story flags or quests (default 0) |
| `BB_DYNAMIC_SHADOWS_ENHANCED` | =0 / 2 / 3 (legacy 1=2): 0=Default, 2=Enhanced (Full), 3=Enhanced (Balanced: player torch & static world lights) |
| `BB_EVDEV_TOUCHPAD` | =0: no DualSense/DualShock touchpad through evdev |
| `BB_FIRE_HEAT_HAZE` | =1 / 0: Convective heat-haze air refraction above hot flames (Native PostFX) |
| `BB_FPS` | =uncap (default) / 90 / 60 / 30: the frame rate (the launcher's) |
| `BB_FPS_LIMIT` | =N: frame rate limit (the launcher's) |
| `BB_FRAME_GEN` | =fsr3 / dlss / fsr_amd (1: fsr3): frame generation |
| `BB_FRAME_STATS` | set: frame statistics in the log every 5 s and slow frames (the launcher's statistics switch) |
| `BB_FSR1` | =1: enable FSR 1 fallback upscaling |
| `BB_FSR411_DIR` | the FSR 4.1.1 assets folder (default fsr4_411) |
| `BB_FSR411_VARIANT` | =int8 / fp8 / fp8emu / navi2 / lite: FSR 4.1.1 model variant (default: the menu's model) |
| `BB_FSR4_DIR` | the FSR 4 v07 assets folder (default fsr4_shaders) |
| `BB_FSR_SHARPNESS` | =0..1: RCAS sharpening (the menu's) |
| `BB_FULLSCREEN` | =0 / 1 / exclusive: window mode |
| `BB_GAMEPAD` | =SDL GUID or part of the name: the controller to use (the launcher's) |
| `BB_GAME_DIR` | the game's folder (with eboot.bin) |
| `BB_GAME_MENU` | =0: no port pages in the game's System menu |
| `BB_GPU_ID` | =N: the GPU to use, by Vulkan index (the launcher's) |
| `BB_GPU_PROFILE` | =1: GPU profiler: time per labelled pass in the log (the launcher's) |
| `BB_HAND_LANTERN_INTENSITY` | =N (0..300): hand lantern light intensity percent |
| `BB_HDR` | =1: HDR output allowed |
| `BB_HDR_NATIVE` | =1 / 0: True 16-bit Pre-Tonemap FP16 Native HDR10 capture with paper-white HUD isolation (default 1) |
| `BB_HDR_OUTPUT` | =1 / 0: Native 10-bit HDR10 (Rec.2020 ST.2084 PQ) swapchain output |
| `BB_HUD_ANCHOR` | =0: on wide screens the HUD stays in the 16:9 middle |
| `BB_HW_RT` | =0: disable Vulkan hardware ray tracing extensions (VK_KHR_acceleration_structure / VK_KHR_ray_query) even on RT-capable GPUs |
| `BB_INSTANT_SPRINT` | =0 / 1: remove 400 ms sprint hold delay (0 ms on keyboard Shift, 200 ms on gamepad Circle; default 0) |
| `BB_INTEL_TONEMAP_FIX` | =0 / 1: Intel CPU tone mapping fix patch off / on (default on on Intel) |
| `BB_JITTER` | =0 / 1: upscaler camera jitter (the menu's) |
| `BB_JUMP_GAP_MS` | =N (default 70): pause around a keyboard jump while running |
| `BB_JUMP_TAP_MS` | =N (default 70): press length of a keyboard jump while running |
| `BB_KB_TURN_MODE` | =snappy/balanced/smooth: keyboard WASD turn curve smoothness (with 0 ms dodge/attack snap) |
| `BB_KEY_FALL_MS` | =N (default 45): keyboard stick release time |
| `BB_KEY_RISE_MS` | =N (default 70): keyboard stick rise time |
| `BB_KEY_TURN_DPS` | =N (default 1100): keyboard stick turn speed in degrees a second |
| `BB_LAMP_BONFIRE` | =0 / 1: Rest at Lamps (Bonfire Mode) — lit lamps refresh area, refill from storage, and open native travel/workshop menu (default 0) |
| `BB_LANGUAGE` | =N: the game's language, PS4 number (1 English, 8 Russian; the launcher's) |
| `BB_LARGE_HEAPS` | =1 / 0: larger graphics heaps for texture packs on / off (default: detected) |
| `BB_LAYER_MEMORY` | =1 / 0: the layer's memory module (default on non-AMD GPUs) |
| `BB_LOW_LATENCY` | =off / on / boost: NVIDIA Reflex / AMD Anti-Lag (the menu's) |
| `BB_MAIN_HEAP_MB` | =N: Bloodborne MAIN heap (Heap#4097) size in MiB (default 768, 0=stock PS4 524, range 524-960) |
| `BB_MENU_LANGUAGE` | =ru / en / ...: the port's menu language (default: the launcher's, else the system's) |
| `BB_MENU_POINTER` | =0: no mouse pointer in the game's menus |
| `BB_MODS_ENABLED` | =0: no mods |
| `BB_MOON_PHASE` | =default/morning/evening/night/blood_moon (or 0..4): visual-only Moon Phase / Time of Day override without mutating story flags or saves (default 0) |
| `BB_MOTION_BLUR_CAMERA` | =off / low / default / high: FPS-normalized camera motion blur (default = PS4 30-FPS parity) |
| `BB_MOTION_BLUR_OBJECT` | =off / low / default / high: FPS-normalized per-object motion blur (off also skips CPU Pass 0x2e) |
| `BB_MOUSE_AUTO_ROTATE` | =1: the game's camera auto rotation also with the mouse |
| `BB_MOUSE_DEADZONE` | =N (default 16 of 127): mouse look dead zone |
| `BB_NATIVE_MOUSE` | =0: mouse look through the right stick instead of the camera hook |
| `BB_NATIVE_POSTFX` | =1 / 0: Native Vulkan 1.3 PostFX base renderer (default 1; set 0 for legacy Yebis2 A/B debug) |
| `BB_NET_BACKEND` | =thd / local_chalice / yharnam_together: online backend |
| `BB_OBJECT_MOTION` | =0 / 1: motion vectors of moving objects (the menu's) |
| `BB_ONLINE` | =1: online play (the launcher's) |
| `BB_ONLINE_FPS_CAP` | =N: maximum FPS cap while playing online |
| `BB_P2P_PORT` | =N: the UDP port for P2P online traffic (default 3658, 0: any) |
| `BB_PAD_DEADZONE` | =N (default 2): stick radial inner dead zone |
| `BB_PAD_DEADZONE_OUTER` | =N (default 127): stick radial outer limit |
| `BB_PAD_FOLLOW` | =0: off (default on): open all connected gamepads and automatically follow whichever receives input |
| `BB_PAD_MOTION` | =0 / 1: motion sensor emulation (over bbport.ini pad_motion) |
| `BB_PARTY_HUD` | =0: disable co-op party HUD banner |
| `BB_PATCHES` | =name,...: extra patches by name (patches.py) |
| `BB_PCSS_SHADOWS` | =1: PCSS contact-hardening soft shadows for 4K CSM and point-light VSM |
| `BB_PLAYER_LIGHT_INTENSITY` | =N (0..300): player ambient fill light intensity percent |
| `BB_PROCESS_PRIORITY` | =normal / above / high: process priority on Windows (default above) |
| `BB_RCAS` | =0: disable AMD RCAS sharpening pass |
| `BB_RCAS_ATTENUATION` | =N: RCAS sharpening attenuation |
| `BB_REACTIVE` | =1: FSR reactive mask (the menu's) |
| `BB_REACTIVE_MAX` | reactive mask maximum (the menu's) |
| `BB_REACTIVE_SCALE` | reactive mask scale (the menu's) |
| `BB_REACTIVE_THRESHOLD` | reactive mask threshold (the menu's) |
| `BB_REALISTIC_FIRE_FLICKER` | =0: disable organic bonfire/torch fire flicker |
| `BB_RENDER_RES` | =WxH: render resolution through the startup patch (compatibility) |
| `BB_RTAO` | =0 / off: kill-switch disabling Hardware RTAO (falls back to VBAO when Ambient Occlusion is set to RTAO) |
| `BB_RT_GI` | =0 / off / low / medium / high (or 0..3): Hardware Ray-Traced Global Illumination (default 0; =0 acts as hard kill-switch) |
| `BB_RT_GI_INTENSITY` | =0.20..2.00: Hardware RT-GI indirect bounce intensity multiplier (default 1.00) |
| `BB_RT_PRESET` | =off / hybrid_low / hybrid_medium / hybrid_high / custom (or 0..4): Master Ray Tracing preset (default off) |
| `BB_RT_REFLECTIONS` | =0 / off / low / medium / high (or 0..3): Hardware Ray-Traced Reflections (default 0; =0 acts as hard kill-switch) |
| `BB_RT_SHADOWS` | =0 / off / low / medium / high (or 0..3): Hardware Ray-Traced Shadows for Moon and unlimited local lights (default 0; =0 acts as hard kill-switch) |
| `BB_SAVE_LOG` | =1: the log and frame statistics also kept in logs/ |
| `BB_SHADNET_NPID` | the shadNet account name (the launcher's) |
| `BB_SHADNET_PASSWORD` | the shadNet account password (the launcher's) |
| `BB_SHADNET_SERVER` | the shadNet server |
| `BB_SHADNET_TOKEN` | the shadNet account token (the launcher's) |
| `BB_SHADNET_WEBAPI` | the shadNet web API server |
| `BB_SHADOW_QUALITY` | =0..4: shadow map quality preset |
| `BB_SKIP_CPU_CHECK` | =1: skip the check of the CPU's bsr/bsf behaviour before the game starts |
| `BB_SKIP_GAME_CHECK` | =1: start with game files that did not pass the check |
| `BB_SSAO_QUALITY` | =1 / 0: multi-scale GTAO/SSAO remaster enhancement |
| `BB_SSGI` | =1: Horizon-Based Screen-Space Global Illumination (indirect fire/sky bounce lighting) |
| `BB_SSR_QUALITY` | =1 / 0: Native Vulkan 1.3 Compute Hi-Z SSR quality (1=Ultra full-res, 0=Standard half-res) |
| `BB_TEXTURE_QUALITY` | texture quality over bbport.ini's texture_quality |
| `BB_THD_ONLINE_ID` | The Hunter's Dream online name (the launcher's) |
| `BB_THD_TOKEN` | The Hunter's Dream account token (the launcher's) |
| `BB_TORCH_LIGHT_INTENSITY` | =N (0..300): torch light intensity percent |
| `BB_TRUE_BLACK_HDR` | =1 / 0: True Black / OLED contrast de-haze |
| `BB_UI_INTERP` | =0 / 1: high-FPS smooth Scaleform GFx UI animation interpolation & FPS-invariant HUD HP/Stamina bars (default 1) |
| `BB_UI_UPSCALE` | =0..2: UI texture upscale mode |
| `BB_UPNP` | =1: UPnP port forwarding for online play |
| `BB_UPSCALER` | =none / fsr3 / fsr4 / dlss / ...: the upscaler over the menu's (scripts, A/B) |
| `BB_UPSCALER_MIP_BIAS` | =auto/-2..0: extra negative G-buffer texture LOD bias under DLSS/FSR (default auto: -1.0 DLSS/FSR 4, -0.5 FSR 3.1) |
| `BB_UPSCALE_PRESET` | the upscaler quality preset (the menu's) |
| `BB_URN_INCENSE_FIX` | =0 / 1: Incense Urns Fix — replaces floating bare-lid urn candle flames with rising incense smoke & smooth fade-out on break (default 0) |
| `BB_USER_NAME` | the PS4 user name (default Hunter) |
| `BB_VOLUMETRIC_FOG` | =0 / off / subtle / atmospheric (or 0..2): Native Vulkan 1.3 Volumetric Froxel Fog (default 0; =0 acts as hard kill-switch) |
| `BB_WINDOW_MODE` | =fullscreen / borderless / windowed: startup window mode |

## Tuning (394)

Defaults to change on a machine where they misbehave, workarounds, and switches that turn a fix off for comparison.

| Variable | What it does |
|---|---|
| `BB_ACQUIRE_FENCE` | =0/1: override synchronous vkWaitForFences on vkAcquireNextImageKHR (default 0; set 1 for legacy WSI workarounds) |
| `BB_ADAPTIVE_SPIN_MARGIN` | =0: disable adaptive frame-pacer spin margin |
| `BB_ADB` | path of adb for BB_APP0_ADB (default: adb) |
| `BB_ADHOC_OPT` | =0: disable Track #2 CPU-1 AdhocDraw optimizations (AVX2 Frustum/Skin, FastDeque, TLSF; default 1) |
| `BB_AMD_ANTILAG_CAPPED` | =1: opt-in (default off): allow AMD Anti-Lag 2 while an FPS cap is active (auto-paused under FPS cap by default) |
| `BB_APP0_ADB` | =serial: the game's files fetched from a phone over adb on first open |
| `BB_ASYNC_COMPUTE` | =0: disable dedicated hardware Async Compute Queue overlap (default 1 when a compute-only queue family exists) |
| `BB_ASYNC_FENCES` | =1: signal EoP fences asynchronously after host copies |
| `BB_ASYNC_PIPELINE_THREADS` | =N: threads compiling pipelines in the background |
| `BB_ASYNC_POSTFX_BLOOM` | =0: disable Async Compute Bloom + Auto-Exposure overlap behind MotionBlur + DoF (default 1) |
| `BB_ASYNC_SUBMIT` | =0: the presenter submits the frame itself instead of a submit thread |
| `BB_ASYNC_VSM_BLUR` | =0: disable Async Compute VSM cubemap blur overlap behind G-Buffer (default 1) |
| `BB_AS_0_3` | =1: run with 0.3 compatibility memory/sync flags (run.sh) |
| `BB_AUDIO` | =none: no audio device (headless runs) |
| `BB_AUDIO_GAIN` | =f: master audio gain multiplier 0..8 (default 1.0) |
| `BB_AUTO_BAKE` | =1 / 0: background shader auto-baker (default 1) |
| `BB_AUTO_NOHIZ` | =0 (run.sh): no automatic RADV_DEBUG=nohiz on the GPUs that need it |
| `BB_BAKE_PSO_THREADS` | =N: worker threads used for boot PSO baking |
| `BB_BILATERAL_COMPUTE` | =0: disable Pack #3 Compute + LDS 12-tap bilateral shadow blur (ps_11ffdfb5; default 1) |
| `BB_BIND_MEMO` | =0: every resource binding takes the full path (no memo) |
| `BB_BLINK_HOLD` | =0: disable high-FPS character blink hold-time fix |
| `BB_BLOOM_HALF_RES` | =0: disable half-resolution bloom pyramid start in NativePostFX (default 1) |
| `BB_BREADCRUMBS` | =0: no GPU breadcrumbs (what the GPU was drawing at a hang) |
| `BB_CACHE_META_MEMORY` | =0: off (default on): keep shader cache .meta records and filename index in RAM during gameplay |
| `BB_CAMERA_FOLLOW_HOOK` | =0: disable 3-mode camera follow smoothing hook (Original PS4 / Balanced / Locked; default 1) |
| `BB_CAP_DT_STABILIZE` | =0: disable debt-conserving simulation dt stabilization around active FPS cap (default 1) |
| `BB_CHALICE_DB` | =path: override path to data/chalice_glyphs.json for the built-in Chalice Server |
| `BB_CHALICE_PORT` | =N: explicit 127.0.0.1 TCP port for the built-in Chalice Server (default: ephemeral free port) |
| `BB_CHALICE_USER` | =name: local offline hunter Online ID for the built-in Chalice Server (default OfflineHunter) |
| `BB_CHR_SYNC_STEP` | =0: disable high-FPS character sync step fix |
| `BB_CHUNK_TEXTURES` | =0: texture data copied instead of read in place from guest memory chunks |
| `BB_CHUNK_UPLOADS` | =0: uploads through CPU staging instead of binding guest memory in place |
| `BB_CLEAN_PACER` | =0: disable clean frame pacer |
| `BB_CLOTH_DAMP` | =value: Havok Cloth high-FPS PBD micro-jitter damping retention per 1/30 s (default 0.94; 1.0 disables) |
| `BB_CLOTH_FIX` | =0: disable continuous-time Havok Cloth constraint adaptation, hclWorld-dt sync, native SprjDirWind, and smooth 30 Hz wind turbulence (default 1) |
| `BB_CLOTH_FIXED30` | =0: opt into experimental per-frame native Havok Cloth instead of default fixed-30 Hz simulation + arbitrary-FPS rigid-pose interpolation (default 1) |
| `BB_CLOTH_FRICTION` | =0: disable dt-adapted Havok Cloth collision friction hooks (default 1) |
| `BB_CLOTH_POST_COLLIDE` | =0/1/2: optional per-render-frame live body/capsule/LocalRange pushout in BB_CLOTH_FIXED30=1 mode (0=off [default], 1=LocalRange+colliders, 2=StretchLink+LocalRange+colliders) |
| `BB_CLOTH_SEED` | =0: disable smooth 30 Hz continuous-time cloth wind turbulence & gust interpolation (0x1053b90/0x10523db/0x1052bcc) independently (default 1) |
| `BB_CLOTH_STIFF_EXP` | =value: override Havok Cloth high-FPS elastic stiffness exponent (default 1.725 = Havok -cloth_exponent) |
| `BB_CLOTH_SYNC` | =0: disable HookClothWorldSync (0xfd54a2) independently (default 1) |
| `BB_CLOTH_TYPE5` | =0/1/2/3: hclLocalRangeConstraintSet high-FPS mode (3=exact exponential relaxation for stiff<1.0 + unscaled 1.0 cages [default], 0=unscaled, 1=scale all by elastic_scale, 2=30 Hz pulse) |
| `BB_COMMIT_IMPORT_LOCKED` | =1: guest memory commits import under the lock |
| `BB_COMPUTE_RELEASE_FLUSH` | =0: work before a compute release waits for the rest of the frame |
| `BB_CONSTANTS_IN_PLACE` | =1: shader constants bound in place from guest memory instead of copied |
| `BB_CONSTANT_RING_MB` | =N: size of the constant ring in MiB |
| `BB_CONSTRAM_GPU_WAIT` | =0: a constant RAM dump does not wait for queued draws reading it (DoF artifacts #44) |
| `BB_CONSTRAM_PIPE` | =0: a constant RAM dump waits for all queued draws |
| `BB_CONSTRAM_STREAM` | =0: disable direct constant-RAM streaming |
| `BB_COOP_EVENTS_DIR` | =path: cached patched boss event directory for Yharnam Together co-op |
| `BB_COPY_DEST_GAP` | =bytes: merge gap of copy shader destinations (default 256) |
| `BB_COPY_DEST_PRECISE` | =0: the whole bound destination of a copy shader counts as written |
| `BB_COPY_DST_GAP` | =N: max byte gap when coalescing HLE buffer copies |
| `BB_COPY_ELIDE` | =0: disable redundant image/buffer copy elision |
| `BB_COPY_GPU_BUFFERS` | =0: command buffers decoded from guest memory instead of a copy per submission |
| `BB_COPY_HLE` | =0: disable Pack #6 1:1 SampleColor1 hardware DMA copy HLE (ps_86e96401; default 1) |
| `BB_COPY_HLE_DEFER` | =0: disable deferred HLE buffer copy batching until first consumer (default 1) |
| `BB_COPY_HLE_MERGE` | =0: disable adjacent buffer copy-shader range merging & small-block streaming (default 1) |
| `BB_COPY_MERGE_KB` | =N: copy shader ranges closer than N KiB merged (default 64) |
| `BB_COPY_SHADER_NATIVE` | =0: the copy shader's list read on the CPU |
| `BB_COPY_THREADS` | =N (0-16): threads for large guest memory copies |
| `BB_COPY_UI_DEPTH` | =1: copy UI depth buffer during upscaler pass |
| `BB_CPU2_OPT` | =0: disable Stage-A CPU-2 optimizations (SmpL1 / PassSkip / CullSkip / PsoFast; default 1) |
| `BB_CSM_BIAS_CLAMP` | =float (default 0.01): depth bias clamp for CSM shadow atlas passes |
| `BB_CSM_CADENCE` | =0 / 1 / 2 / 3: far directional CSM Cascade 2 & 3 temporal cadence (0 off, 1 adaptive default, 2 2-phase, 3 4-phase) |
| `BB_CSM_CONST_BIAS` | =float (default 100.0): minimum constant depth bias floor (D32_SFLOAT ULPs) for CSM shadow atlas passes |
| `BB_CSM_DEFER_FALLBACK` | =0 / 1: defer simultaneous second far-CSM cascade rebuild by 1 frame on soft transitions instead of running kCsmFilterFull in the same frame (default 1) |
| `BB_CSM_FAR_RATE` | =N: far CSM cascade update interval in frames |
| `BB_CSM_SLOPE_BIAS` | =float (default 4.0, 0: raw gparam 0.005): minimum slope-scaled depth bias floor for CSM shadow atlas passes |
| `BB_CSM_STATIC_CACHE` | =0 / 1: split static/dynamic 4-cascade directional CSM shadow caching (default 1; auto-disabled on low-VRAM GPUs) |
| `BB_DEFLATE_LEVEL_1` | =0: keep stock deflate level 9 instead of level 1 for saves |
| `BB_DELTA_PUSH_DESC` | =0: disable delta push-descriptor updates |
| `BB_DESC_SET_CACHE` | =2: force legacy descriptor set cache over push descriptors |
| `BB_DIRECT_BUF_VRAM_MB` | =N: max DeviceLocal VRAM in MiB for DirectBuffers before spilling to system RAM (default 512 on <=4.5 GiB, 1024 on <=6.5 GiB, unlimited above) |
| `BB_DIRECT_IMPORT_LOCKED` | =1: direct memory imports under the lock |
| `BB_DIRECT_MEMORY_ACCESS` | =1: shadPS4's direct memory access mode of the shader translator |
| `BB_DIRECT_RING` | =1 / 0: compact DirectVulkan hardware-init & VGT ring packets (default follows BB_DIRECT_VULKAN) |
| `BB_DIRECT_SEGMENT` | =0: the presenter waits for the recording threads instead of taking its own command segment |
| `BB_DIRECT_SHADER_BIND` | =1 / 0: compact DirectVulkan shader bind packets in libSceGnmDriver (default follows BB_DIRECT_VULKAN) |
| `BB_DIRECT_VULKAN` | =1 / 0: master toggle for Direct Vulkan RHI packets & fast paths (0 = legacy PM4 fallback) |
| `BB_DISABLE_HTTPS` | =1: the game's HTTPS requests go out as plain HTTP (online) |
| `BB_DISPLAY_LOCK` | =0: disable Steam Deck / Wayland display lock |
| `BB_DLSS_SYNC` | =1: add extra DLSS barrier synchronization |
| `BB_DONT_CARE_OFF` | =1: disable G2.2 LOAD_OP_DONT_CARE for full-screen overwriting passes (default 0) |
| `BB_DRAW_BUNDLE` | =1 / 0: opt-in fuse per-draw DirectVk state + draw packets into Op::DrawBundle (default 0) |
| `BB_DRAW_PIPE` | =0 / N: the draw pipeline off, or its depth |
| `BB_DRAW_PREP_ASYNC_BUILD` | =0: disable async draw-prep command building |
| `BB_DRAW_PREP_WORKERS` | =N (0..16): draw preparation worker thread count |
| `BB_DYN_SHADOW_ALL_CASTERS` | =0: restrict Enhanced local shadow passes to vanilla VSM-only casters (bit 2) instead of all solid CSM/VSM props/urns/destructibles (0x6, default 1) |
| `BB_DYN_SHADOW_BONFIRE_NEAR` | =float: bonfire dynamic shadow near-plane distance |
| `BB_DYN_SHADOW_ENEMY_TORCH_NEAR` | Cubemap near clip plane in meters for enemy-held Torches in Enhanced mode (default 0.28) |
| `BB_DYN_SHADOW_EXT_FACES` | =0: keep stock 48-face (8 cubemap) local shadow limit instead of extending to 144 faces (24 cubemaps) via viewIdx banks 0/8/9 in Enhanced mode (default 1) |
| `BB_DYN_SHADOW_FACE_CULL` | =0: disable dynamic shadow cubemap face culling |
| `BB_DYN_SHADOW_HIZ_CULL` | =0: disable GPU Hi-Z point-light sphere occlusion culling for wall-occluded promoted lights in Enhanced mode (default 1) |
| `BB_DYN_SHADOW_LANTERN_NEAR` | Cubemap near clip plane in meters for player Hand Lantern in Enhanced mode (default 0.22) |
| `BB_DYN_SHADOW_LANTERN_SKIP_PLAYER` | =0: disable excluding local Player Chr/equipment/lantern-cage self-casters from the waist Hand Lantern shadow cubemap in Enhanced mode (default 1) |
| `BB_DYN_SHADOW_MAX_PROMOTED` | =N: max promoted shadow-casting local lights |
| `BB_DYN_SHADOW_POOL` | =0: keep vanilla 256pxx2 local cubemap shadow pool instead of upgrading to 512pxx4/256pxx8/128pxx8/64pxx4 (default 1) |
| `BB_DYN_SHADOW_PROMOTE` | =0: disable Phase 2 Milestone 3 smart promotion of Torch/Lantern/Enemy/World point lights to shadowed cubemaps in Enhanced mode (default 1) |
| `BB_DYN_SHADOW_TORCH_NEAR` | Cubemap near clip plane in meters for player-held Torch in Enhanced mode to clip torch stick/hand self-shadowing (default 0.26) |
| `BB_DYN_SHADOW_WORLD_NEAR` | Cubemap near clip plane in meters for world/enemy point lights in Enhanced mode (default 0.14) |
| `BB_EARLY_FRAGMENT_TESTS` | =0: disable SPIR-V EarlyFragmentTests optimization |
| `BB_EVENT_FRAMES_FIX` | =0: off (default on): keep EMEVD scripted frame waits at 1/30 s above 30 FPS (fixes Doll level-up kneel) |
| `BB_EZ_COPY` | =0: disable optimized EZ task copy path |
| `BB_EZ_NODE_CACHE` | =0: disable EZ node lookup cache |
| `BB_FAST_LOAD` | =0 / 1: host SIMD zlib .dcx decompression, 500 Hz loading-screen pacer, P-core loader affinity, and async save fsync (default 1) |
| `BB_FAST_LOAD_FIFO_BYPASS` | =0: disable fast-load FIFO bypass on loading screens |
| `BB_FAST_LOAD_PARTS` | =0: keep stock 20 map-block parts/frame cap during loading screens (default 1 = all parts/frame) |
| `BB_FAST_LOAD_WAIT` | =0: keep stock 100 ms inter-area loading countdown instead of 3-frame loading wait (default 1) |
| `BB_FAST_MEMCPY` | =0: disable fast memcpy hook in high-FPS engine module |
| `BB_FAST_SELECT` | =0: disable 512-way fast graphics pipeline selection |
| `BB_FAULT_WINDOW` | =KiB: window unprotected around a guest write fault (default 256) |
| `BB_FG_DEBOUNCE` | =N: frame generation scene-cut debounce frame count |
| `BB_FIXED_ARENA` | =1 / 0: force the fixed arena on or off (tests) |
| `BB_FIXED_PRESET_RES` | =1: lock render resolution to upscaler preset ratio |
| `BB_FIX_CHARA_ID` | =0: without the character id guard fix |
| `BB_FIX_HIT_COLLECTOR` | =0: without the hit collector overflow fix |
| `BB_FIX_PLAY_TIME` | =0: without the play time fix at high frame rates |
| `BB_FLIP_AHEAD` | =N (default 1, 0 off): the buffer shown before a flip goes back to the game that many flips early |
| `BB_FLIP_RATE` | =N: the flip rate the game asks for replaced (0: every vblank; games without frame rate hooks) |
| `BB_FMOD_RING_GUARD` | =0: disable FMOD audio ring use-after-free guard |
| `BB_FORCE_INDIRECT_GUARD` | =1: force GPU IndirectGuard checks even on native DirectBuffers |
| `BB_FORCE_LEGACY_PREUPLOAD` | =1: force legacy BufferCache pre-upload path |
| `BB_FORCE_PATCHES` | =1: force re-applying boot.bin patches ignoring stamp cache |
| `BB_FRAMES_AHEAD` | =N (default 1): guest frames the command processor may run ahead of the GPU |
| `BB_FRAME_HOOKS` | =0: the community's frame rate patches instead of the port's hooks |
| `BB_FSE_DISALLOW` | =0: allow VK_EXT_full_screen_exclusive |
| `BB_FSR3_FP32` | =1: FSR 3.1 without its FP16 shader variants (#85) |
| `BB_FSR3_WAVE32` | =1: FSR 3.1 without its wave64 shader variants (#85) |
| `BB_FSR4_FORCE` | =1: allow FSR 4 on GPUs without hardware INT8 dot4 acceleration (e.g. RDNA 1, debug only) |
| `BB_FSR4_LINEAR` | =0: FSR 4 gets the encoded frame as before |
| `BB_FSR4_OPT` | =0: FSR 4 v07 passes without the optimized set (opt/) |
| `BB_FUSE_LIGHT_CMB_ALBEDO` | =0: disable compute-HLE GXLightCmbAlbedo fusion |
| `BB_FX_INIT_CLEAR` | =0: the effect buffers' initialization clears through the game's path |
| `BB_GAME_ENGINE` | =0/1/2: Native C++20 CPU 1 Game Engine mode (2=NativeOpt [default], 1=1:1 PS4 parity, 0=off/stock eboot.bin) |
| `BB_GARLIC_VRAM` | =0 / 1: VRAM copies of the game's GPU memory off / on (default: on discrete GPUs) |
| `BB_GBUF_DEPTH_PREPASS` | =0 / 1: Position-only opaque depth pre-pass before Static G-Buffer MDI color shading to eliminate overdraw (1=on [default], 0=off) |
| `BB_GBUF_SORT` | =1 / 0: coarse 4-bucket front-to-back G-Buffer draw reordering (default 0: opt-in, breaks coplanar ground blood decals) |
| `BB_GC_BUDGET_MB` | =N: texture cache budget in MiB, as on integrated GPUs |
| `BB_GC_IDLE_SECONDS` | =N (default 20): unused textures evicted after N seconds |
| `BB_GC_PRESSURE_IDLE_SECONDS` | =N (default 5): the same under memory pressure |
| `BB_GC_SMALL_MARKS` | =P,C: pressure and critical marks in percent on small cards |
| `BB_GDS_SUBGROUP` | =0: emit per-lane GDS atomics instead of subgroup-aggregated DataAppend/DataConsume |
| `BB_GPARAM_EMPTY_SNAP` | =0: without instant-snapping empty GParam banks (restores 0.5 s blend from defaults) |
| `BB_GPARAM_LERP_FIX` | =0: without the GParam integer lerp >30 FPS truncation fix |
| `BB_GPU_BINDLESS` | =0 / 1 / 2: GPU-Driven Tier 2 Set 2 Bindless Textures & Materials registry (auto-follows BB_GPU_GBUF_MDI [default 1=active], 0=off, 1=active, 2=dry-run audit) |
| `BB_GPU_CCD` | =0 / 1: pin GPU threads to specific AMD CCD on Win32 |
| `BB_GPU_CLUSTERED_LIGHTS` | =0 / 1 / 2: Stage 2 Forward+ 3D Clustered Light Culling + single-pass unshadowed deferred PBR lighting (0=off, 1=active [default], 2=dry-run audit) |
| `BB_GPU_COMMAND_WRITES` | =0: GPU command writes not done in place |
| `BB_GPU_DATA_CHECK` | =0: GPU-written data not checked before CPU reads (#122) |
| `BB_GPU_GBUF_HIZ` | =0 / 1: Two-Phase Forward-Z Max-Z Hi-Z GPU occlusion culling for Static G-Buffer MDI (1=on [default], 0=off) |
| `BB_GPU_GBUF_LOD` | =0 / 1: GPU-driven LOD 0/1/2 selection and distance culling for Static G-Buffer & Shadow MDI (1=on [default], 0=off -> CPU LOD) |
| `BB_GPU_GBUF_MDI` | =0 / 1 / 2: GPU-Driven Tier 2 Static G-Buffer compute culling and MDI (0=off, 1=active [default], 2=dry-run audit) |
| `BB_GPU_HEAP_STEP_WAIT` | =0: disable GPU heap step catch-up wait |
| `BB_GPU_LABELS` | =1 / 0: GPU-written labels on / off (default off on AMD GFX8) |
| `BB_GPU_LABELS_PORTABLE` | =1: portable GPU label writes |
| `BB_GPU_SHADOW_MDI` | =0 / 1 / 2: GPU-Driven Tier 1 batched shadow culling and MDI (0=off, 1=active [default], 2=dry-run audit) |
| `BB_GPU_SKINNING` | =0 / 1 / 2: Stage 3 GPU Compute Skinning + ping-pong curr/prev vertex pool (1=active [default], 0=off, 2=dry-run audit) |
| `BB_GPU_SKIN_GBUF` | =0 / 1 / 2: Stage 3 Step 3.2B Skinned G-Buffer MDI & deterministic Character MV (1=active [default], 0=off, 2=dry-run audit) |
| `BB_GPU_SKIN_SHADOW_CUTOUT` | =0 / 1: Stage 3 Step 3.2C Skinned Cutout Shadows MDI via Set 2 Bindless (1=on [default when BB_GPU_SKINNING=1], 0=disable cutout shadows only) |
| `BB_GPU_SKIN_VEL` | =0 / 1: Stage 3 Step 3.2D 720p Skinned Motion Blur / Object-Velocity Pass MDI (1=on [default when BB_GPU_SKINNING=1], 0=disable velocity MDI only) |
| `BB_GPU_SPIN_US` | =N: microseconds the GPU thread spins before sleeping (default 200 with 12+ threads) |
| `BB_GPU_TIMESTAMPS` | =0: timestamps written by the CPU instead of the GPU |
| `BB_GPU_WRITES_IN_PLACE` | =1: GPU-written buffers in place with write tracking, as before |
| `BB_GPU_WRITE_TWINS` | =1: VRAM twins of GPU-written guest pages |
| `BB_GPU_WRITE_TWINS_MAX` | =N: pages with at most N GPU-written ranges get twins (default 1024) |
| `BB_GRAPHICS_WAVE64` | =1: force Wave64 subgroup size for graphics pipelines |
| `BB_GUEST_GPU_MEMORY` | =0: disable guest GPU memory page-watch registration |
| `BB_GUEST_HOOKS` | =0: no guest code hooks at all (aspect ratio, HUD, mouse, fixes) |
| `BB_GUEST_IN_PLACE` | =1 / 0: zero-copy guest vertex/index buffer reads in place |
| `BB_GUEST_MEMORY` | =dmabuf / host / private: how guest memory is shared with the GPU (default per vendor) |
| `BB_GUEST_MXCSR` | =hex (default 9fc0): guest thread x86 MXCSR register (PS4 FTZ+DAZ) |
| `BB_GUEST_UNCACHED` | =1: guest memory only in memory types the GPU reads past its caches |
| `BB_GUEST_VRAM` | =1 (experiment): direct memory in VRAM mapped through the PCI BAR |
| `BB_GX_COMMAND_HEAP` | =0: without the larger GX command heap patch (patches.py) |
| `BB_GX_COMMAND_HEAP_KB` | =N: GX per-frame command heap size in KiB |
| `BB_GX_EXTRA_WORKERS` | =0..6: Override extra PC GXWorker threads beyond PS4 6 (auto-sized by core count in BB_GAME_ENGINE=2: <=12t->0, 13..19t->2, 20..27t->4, >=28t->6) |
| `BB_GX_FRAME_POOL_FIX` | =0: disable GX per-frame pool exhaustion stability fix |
| `BB_GX_MAX_WORKERS` | =1..6: Cap primary GXWorker concurrency (default 4 on 5..6 hardware-thread CPUs to keep 2 cores free for DrawPipe, else 6) |
| `BB_GX_MODULES` | =all / list: native C++20 GX engine module selection |
| `BB_GX_REGION_MB` | =160..416 (default 160): Bloodborne in-game GX range allocator size in MiB (runtime upgrades cache to 1024 MiB via BB_RENDER_RESOURCE_CACHE_MB) |
| `BB_GX_TASK_STEALING` | =0: disable GX worker task stealing in shadow/light culler |
| `BB_GX_WORKERS_GPU_CCD` | =1: pin GXWorker threads to the secondary GPU L3 domain on Multi-CCD CPUs |
| `BB_HDR_COLOR_PRESERVE` | =F (default 0.80): Pre-tonemap highlight chromaticity preservation (0.00..1.00) |
| `BB_HDR_HIGHLIGHT_BOOST` | =F (default 1.00): HDR10 highlight boost into display headroom (0.00=Off .. 1.50=Max) |
| `BB_HDR_PAPER_WHITE` | =N (default 200): HDR10 3D scene paper-white luminance in nits (80..500) |
| `BB_HDR_PEAK_NITS` | =N (default auto / 1000): Peak HDR10 display luminance in nits (300..4000) |
| `BB_HDR_PREPOST_AA` | =0: run DLAA/DLSS/FSR/TAA on post-tonemap LDR instead of Linear HDR before NativePostFX (default 1) |
| `BB_HDR_UI_NITS` | =N (default 200): HDR10 HUD & menu UI luminance in nits (80..500) |
| `BB_HEAP_GROW` | =0: the graphics heap whole from the start instead of growing on demand |
| `BB_HIT_COLLECTOR_CAP` | =N (default 65536): hits per call before the overflow fix takes over |
| `BB_HONEST_DRAIN_FLUSH` | =0: no flush when the GPU is on its last submission |
| `BB_HONEST_FLIPS` | =1 (experiment): a flip completes once the GPU has finished the frame |
| `BB_HONEST_FLUSH_US` | =N (default 2000): submissions batched over N microseconds while the GPU has work |
| `BB_HONEST_IDLE_BACKLOG` | =bytes (default 64 KiB): queued draws that make an idle GPU get a flush |
| `BB_HONEST_IDLE_FLUSH` | =0: no flush for an idle GPU |
| `BB_HONEST_IDLE_US` | =N (default 200): microseconds of GPU idle before the guest may be waiting |
| `BB_HONEST_LABELS` | =1 / 0: write GPU EoP/compute fence labels strictly after GPU completion |
| `BB_HOST_COPY_WAITS` | =all: host copies always wait, as before |
| `BB_HOT_EFFECTS` | =0: effect settings applied as patches at start instead of live |
| `BB_HOT_PAGES` | =1: hot page tracking |
| `BB_HUD_LOG_SEC` | =N (default 15): seconds between [HUD Telemetry] stdout log blocks |
| `BB_HW_INTERP` | =1 / 0: hardware fragment interpolation SPIR-V rewrite |
| `BB_HW_OCCLUSION_CULL` | =1 / 0: hardware occlusion query culling |
| `BB_IMAGE_TRAPS` | =0: no write traps on image memory |
| `BB_INDIRECT_DISPATCH_GUARD` | =0 / 1: clamp uninitialized compute indirect dispatch counts |
| `BB_INDIRECT_GUARD` | =0: indirect draw and dispatch counts used as the game gives them |
| `BB_INDIRECT_GUARD_MAX` | =N (default 4M): indirect dispatch groups allowed in all |
| `BB_INDIRECT_GUARD_MAX_VERTICES` | =N (default 64M): indirect draws over this run nothing |
| `BB_INGAME_POSTPROC` | =0: keep stock PostProc count instead of tuned PostProc=2 |
| `BB_INPLACE_TEXTURES` | =1: all texture data read in place (off: looked smeared) |
| `BB_INTERP_INT_FIX` | =0 / 1: flat integer interpolation fix off / on (default: on where barycentrics exist) |
| `BB_JOB_SLOT_FIX` | =0: without the render job slot leak fix |
| `BB_KERNEL_CLAMP` | =0: without the effect kernel clamp fix |
| `BB_KEY_SOCD` | =0: off (default on): last-input priority (SOCD) and straight-line 180-degree reversals on keyboard WASD movement |
| `BB_LADDER_SMOOTH` | =0: disable visual ladder climb/slide Y-smoothing (default 1) |
| `BB_LADDER_TRACE` | =1: print per-frame ladder visual smoothing trace to stdout (default 0) |
| `BB_LAYER_GPU_WRITES` | =0 / 1 / 2: where GPU writes may land in VRAM copies (0 nowhere, 1 default) |
| `BB_LAYER_MIRROR_FLOOR_PERCENT` | =N (max 90): VRAM budget share kept for mirrors |
| `BB_LAYER_MIRROR_GROWTH_MB` | =N (default 64, 0 none): room a growing mirror gets |
| `BB_LAYER_READ_TRAPS` | =1: data the GPU wrote into a VRAM copy only is trapped for CPU reads |
| `BB_LAYER_RELOAD_RESET` | =0: blocks reloaded in place keep their state, as before |
| `BB_LAYER_UNMAP_RESET` | =0: unmapped blocks keep their state, as before |
| `BB_LAYER_VOLATILE` | =1: volatile blocks |
| `BB_LAYER_VOLATILE_IN_PASS` | =0: volatile blocks refreshed in render passes too, as before |
| `BB_LAYER_WATCH` | =0: blocks with unannounced bytes get no watched VRAM copy |
| `BB_LAYER_WRITE_TRAPS` | =0: no write traps on layer blocks |
| `BB_LAZY_CLEAR` | =0: disable lazy render-target clear merging |
| `BB_LIGHTSHAFT_HLE` | =0: disable Pack #6 Half-Res FP16 Graphics Light-Shaft HLE (ps_e55e45eb Pass 2; default 1) |
| `BB_LIGHT_ANGLES_FIX` | =0: disable Intel/Xeon area-light rsqrtps asinf/acosf clamp and angle-drift fix (default 1) |
| `BB_LIGHT_GRID_RES` | =WxH: override LightGrid resolution (default adaptive 640x360) |
| `BB_LIGHT_TILE_BATCH` | =0: disable Stage-A local-light tile quad batcher and allow MT compilation (default 1) |
| `BB_LIVE_HYBRID` | =1: the startup resolution patch with live presets over it |
| `BB_LOCAL_SHADOW_TIMESLICE` | =0 / 1: staggered ~60 Hz time-slicing + color-only FullFaceCache for distant (>4.5 m) local lights at high FPS (default 1) |
| `BB_LOW_FPS_SIM_SPLIT` | =0: disable native SkipRender 30Hz+ simulation split for sub-30 FPS caps (default 1) |
| `BB_MAP_LIGHT_GAIN` | =float: multiplier for map art light gain |
| `BB_MEM_SEMAPHORE_ORDER` | =0: memory semaphores without ordering |
| `BB_MICRO_SHADOW_CULL` | =1 / 0: sub-texel shadow caster culling |
| `BB_MID_FLUSH_DRAWS` | =N: mid-frame command buffer flush draw threshold |
| `BB_MOONSIDE_WATER_DEPTH` | =0: disable Moonside Lake live water depth fix |
| `BB_MOVIE_DRAW_WAIT` | =0: disable movie playback draw-wait stability fix |
| `BB_MT_DIRECT_VK` | =0 / 1 / 2: multi-threaded Direct Vulkan 1.3 secondary command buffer recording on GXWorker:1..5 (default 0, opt-in 1/2) |
| `BB_MT_MAIN_THREAD` | =1: allow the game's Main thread (worker 0) to compile secondary command buffers alongside GXWorker:1..5 (default 0) |
| `BB_MT_OCC_CULL` | =1 / 0: worker-thread G-Buffer hardware occlusion culling in secondary command buffers (default 1) |
| `BB_NATIVE_RIBBONS` | =0: disable native C++20 weapon/SFX ribbon pass |
| `BB_NATIVE_SHADERS` | =1 / 0: precompiled native SPIR-V shader replacements |
| `BB_NATIVE_STREAM` | =1 / 0: Stage 5 flat Native Vulkan 1.3 command stream bypassing Gcn::Regs unpack on Stage B (default 1) |
| `BB_NAV_FACES_FIX` | =0: disable deferred Havok AI NavMesh changed-faces block free (default 1) |
| `BB_NET_MODULE` | =path: the online module to load (default gpu/libbbnet20.so beside bb-probe) |
| `BB_NO_CRASH_WATCHER` | =1: disable run.sh crash watcher wrapper |
| `BB_NP_COUNTRY` | =code: the online user's country (default us) |
| `BB_NP_LANGUAGE` | =code: the online user's language (default en) |
| `BB_NULL_VERTEX_INPUT` | =0: off (default on): bind zeroed vertex buffer descriptors as valid float4 zeros instead of VK_FORMAT_UNDEFINED |
| `BB_NVIDIA_EGL` | =0: the launcher leaves the EGL vendor files as they are (#107) |
| `BB_NVIDIA_LIB_DIR` | =dir: extra folder with NVIDIA's libraries for the package |
| `BB_NV_DXGI_SWAPCHAIN` | =0: keep default NVIDIA Vulkan present method instead of DXGI Swapchain |
| `BB_NV_POWER` | =0: leave the NVIDIA driver profile of bb-probe.exe alone (Windows; by default its power management mode is set to prefer maximum performance unless the user chose one) |
| `BB_OCCLUSION_CPU_ZERO` | =0: disable CPU zero-init for occlusion query buffers |
| `BB_OCCLUSION_LABEL_ORDER` | =0: occlusion labels may go ahead |
| `BB_OCCLUSION_QUERIES` | =0: a fixed occlusion result sequence instead of real queries |
| `BB_OCCLUSION_WAIT` | =1: force synchronous wait on HW occlusion queries |
| `BB_OLD_COOP_UI` | =1: use legacy ImGui co-op overlay instead of native Grimoire UI |
| `BB_OPEN_AHEAD` | =0: disable Windows parallel read-only pre-open pool / Linux posix_fadvise WILLNEED for game assets (default 1) |
| `BB_OSD_BLIT_WAIT` | =0 / 1: override present OSD blit wait synchronization |
| `BB_PAD_CENTER` | =lx,ly,rx,ry: the sticks' neutral position |
| `BB_PAD_CENTER_CAL` | =0: no measurement of the sticks' neutral position |
| `BB_PC_MODEL` | =1 / 0: native C++20 PC execution model |
| `BB_PC_MODEL_ANY_GPU` | =1: allow BB_PC_MODEL=1 in-place host memory on any GPU vendor |
| `BB_PIPELINE_CACHE` | =0: no pipeline cache on disk |
| `BB_PIPE_MWAIT` | =0: disable UMWAIT/MWAIT in draw pipeline wait loop |
| `BB_PIPE_PACING` | =0: disable GNM command-pipe submission pacing |
| `BB_PIPE_SIGNALS` | =0: the frame's cache work on the GPU thread instead of the recording thread |
| `BB_PIPE_SPIN_US` | =N: microseconds the draw pipe's threads spin before sleeping |
| `BB_PM4_RECOVER` | =0: a command buffer the game rewrote while read stops decoding, as before |
| `BB_PM4_WAIT_US` | =N (default 20000): command processor wait timeout in microseconds |
| `BB_PORTRAIT_CACHE` | =0: disable disk caching for remastered character portraits |
| `BB_PORTRAIT_FIX` | =0: disable character portrait framing/lighting fix |
| `BB_PORTRAIT_REMASTER` | =0: disable native portrait remaster renderer |
| `BB_PORTRAIT_SSAA` | =0: disable supersampling on character portraits |
| `BB_PORTRAIT_TEMPORAL` | =0: disable temporal accumulation on character portraits |
| `BB_POSTFX_FUSION` | =0: disable 3-in-1 NativePostFX Pass Fusion (MotionBlur + DoF + Tonemap; default 1) |
| `BB_PRECISE_VBLANK` | =0: off (default on): use high-precision sleep grid for <=120 Hz vblank-paced modes |
| `BB_PREP_WORKERS` | =N (0-16): draw preparation threads |
| `BB_PRESENT_BLIT_OWN_QUEUE` | =1: run present blit on dedicated queue |
| `BB_PRESENT_FRAMES` | =N (2..8): override Presenter intermediate Frame pool size (default frames_ahead+1 = 2 when BB_FRAMES_AHEAD>0, else max(swapchain+2,5)) |
| `BB_PRESENT_GATE_POST_KHR` | =0/1: hold Draw(N+1) queue submission off-recorder until vkQueuePresentKHR(N) returns on uncapped AMD Windows Immediate/Mailbox to prevent WDDM cross-queue flip stalls (default auto) |
| `BB_PRESENT_GPU_WAIT` | =0/1: wait for present blit GPU completion before vkQueuePresentKHR on uncapped frames (default 1 on AMD Windows proprietary driver, 0 elsewhere) |
| `BB_PRESENT_MODE` | =Mailbox / Fifo / Immediate: swapchain present mode (default Mailbox) |
| `BB_PRESENT_OWN_QUEUE` | =0/1: use a dedicated Vulkan present queue off graphics queue 0 so draw[N+1] cannot stall vkQueuePresentKHR (default 1 on AMD/Intel, 0 on NVIDIA) |
| `BB_PRESENT_PACE` | =0: disable pipelined p98 / VBlank-safe output present pacing on bb:Present (default 1) |
| `BB_PRESENT_POST_BLIT` | =0: legacy pre-blit pacing order (sleep before blit submit); default 1 submits present blit immediately before GPU wait and pacing sleep |
| `BB_PRESENT_PRIORITY` | =1: opt-in (default off): raise Windows Present/Vblank threads to HIGHEST (never TIME_CRITICAL) |
| `BB_PRESENT_STRICT_ORDER` | =0: disable strict Draw(N)->Blit(N)->Draw(N+1) queue ordering gate on graphics queue 0 (default 1 on all GPUs; vkQueuePresentKHR keeps dedicated queue 1 when available) |
| `BB_PRESENT_THREAD` | =0: present on the vblank thread instead of its own |
| `BB_PRESENT_TIMING` | =0: disable VK_EXT_present_timing hardware scanout timestamp feedback on supported GPUs (default 1) |
| `BB_PRESENT_TIMING_GUARD` | =0: disable automatic stall watchdog for blocking vkGetPastPresentationTimingEXT driver calls (default 1) |
| `BB_PRESENT_VBLANK_LOCK` | =0: disable Windows D3DKMTWaitForVerticalBlankEvent FIFO phase lock for integer-divisor FPS caps on non-VRR monitors (default 1) |
| `BB_PREUPLOAD` | =0 / 1 / 2: background upload of guest GPU memory |
| `BB_PREUPLOAD_MB` | =N (default 16): per-frame VRAM pre-upload budget in MiB |
| `BB_PREWARM_SYNC` | =1: finish V4.2 shader prewarm and UI SFX decode synchronously before entering guest code |
| `BB_PRIVATE_GUEST_MEMORY` | =1 / 0: zero-bloat private CoW guest memory mapping |
| `BB_PS_WAVE32` | =0: disable RDNA Wave32 fragment shader subgroup sizing |
| `BB_PUSH_DESC_TEMPLATE` | =0: disable VkDescriptorUpdateTemplate for push descriptors |
| `BB_RAGDOLL_STEP` | =0: disable high-FPS ragdoll step fix |
| `BB_READBACKS` | =0 / 1 / 2: GPU readbacks off / relaxed (default) / precise |
| `BB_READBACK_LINEAR` | =1: linear images read back to guest memory |
| `BB_READBACK_QUEUE` | =0: no separate queue for readbacks |
| `BB_RECORDER_SPIN_US` | =N: microseconds the Vulkan command recorder thread spins before sleeping |
| `BB_REFLEX_CAP` | =factor (default 2.0, 0=legacy 20 ms): bound Reflex sleep timeout by factor * smoothed frame time |
| `BB_REFLEX_GPU_WAKE` | =0: off (default on): wake NVIDIA Reflex sleep early once the just-submitted frame's GPU work completes |
| `BB_REMO_PREROLL_FAST` | =0: disable PS4-parity 1/30 s stepping during unrendered cutscene pre-roll ticks (default 1) |
| `BB_RENDER_RESOURCE_CACHE_MB` | =N (160: the game's own): the game's render resource cache size |
| `BB_REPLAY_STEP` | =0: disable high-FPS bloodstain replay step fix |
| `BB_RESOLVE_SPIN_US` | =N: draw-pipe Resolve0 spin time in microseconds |
| `BB_RESOLVE_WORKERS` | =N (0-4): threads that check and copy draw resources (stage 2) |
| `BB_RQ_PUSH` | =0: disable render-queue push optimization |
| `BB_RQ_SPLIT` | =0: disable render-queue split optimization |
| `BB_RT_REFL_ATROUS` | =0 / 1: disable/force A-Trous spatial denoise on RT reflections |
| `BB_RT_REFL_TEMPORAL` | =0 / 1: disable/force SVGF temporal accumulation on RT reflections |
| `BB_RT_RTAO_BIAS_MM` | =float: override RTAO ray origin near-bias in millimeters |
| `BB_RT_RTAO_REPROJ` | =0: disable temporal reprojection in hardware RTAO |
| `BB_SAFE_PLACE_30HZ` | =0: keep per-frame safe-place ring push instead of 30 Hz cadence at high FPS (default 1) |
| `BB_SAVE_AUTO_BACKUP` | =0: off (default on): background throttled auto_safepoint save backups under user/savedata_backups/auto_safepoint |
| `BB_SAVE_BACKUP_KEEP` | =N (default 6): number of rolling savegame backups to keep |
| `BB_SCENE_BOTH_SIDES` | =0: disable scene dependency both-sides patch |
| `BB_SCENE_WITHOUT_UI` | =0: cinematics without a UI pass are not finished as scenes |
| `BB_SEMA_SPIN` | =N: Orbis semaphore spin iterations before futex sleep |
| `BB_SFX_EMIT_FIX` | =0: disable high-FPS FXNode emitter interval floor and State-5 infinite-child deadlock guard (default 1) |
| `BB_SFX_HIGHFPS_FIX` | =0: disable high-FPS SFX/particle update timing fix |
| `BB_SF_FONT_SET_FIX` | =0: disable Scaleform font-set race fix |
| `BB_SF_MOVIE_LOCK` | =0: disable Scaleform HUD/movie mutex lock |
| `BB_SF_TEXT_GUARD` | =0: disable Scaleform text buffer guard |
| `BB_SHADER_FAST_FP` | =1 / 0: fast floating-point & safe-rsq SPIR-V pass |
| `BB_SHADOWS` | =1: shadow copies of written buffers on discrete GPUs |
| `BB_SKEL_OCCLUSION_CULL` | =1 / 0: hardware occlusion query culling for distant (>=6m) skinned character/enemy meshes (default 1) |
| `BB_SKIP_NULL_VB_TABLE` | =0: off (default on): skip draws whose vertex buffer table pointer is null (< 64 KiB) |
| `BB_SNAPPY_MENU_CLOSE` | =0: disable snappy high-FPS menu close fix |
| `BB_SOUND_HACK` | =0: saves left untouched (no sound settings fix) |
| `BB_SOUND_WAKE` | =0: disable audio thread wake-up fix |
| `BB_SPIRV_OPT` | =1 / 0: in-process SPIR-V optimizer and shader replacements |
| `BB_SSR_GGX` | =0: disable SSR v2 stochastic Heitz GGX VNDF roughness sampling (default 1) |
| `BB_SSR_SHADING_RATE` | =auto/2x2/2x1/1x2/1x1: VK_KHR_fragment_shading_rate block size for SSR raymarch pass (auto: 2x2 >=4K, 2x1 >=1440p) |
| `BB_SSR_SPD` | =0: disable Phase 2 Vulkan Compute SPD (LDS) for SSR glossy mip pyramid (default 1) |
| `BB_SSR_TEMPORAL` | =0: disable SSR v2 temporal reprojection & variance resolve (default 1) |
| `BB_STAGE_A_OCC_CULL` | =0 / 1: Stage-A G-Buffer hardware occlusion skip before PostDraw (default 0: run on Stage B idle core with 0 ms Stage-A overhead; opt-in 1) |
| `BB_STAGE_PRIORITY` | =0 (default) / 1 / 2: draw stage thread priority off / above normal / highest |
| `BB_STAGING_KEEP_MB` | =N (default 512): upload staging kept when idle |
| `BB_STAGING_KEEP_VRAM_MB` | =N: VRAM staging pool retention limit in MiB |
| `BB_STAGING_TRIM_NV` | =1: enable aggressive gameplay staging pool trim on NVIDIA |
| `BB_SUBMIT_AHEAD` | =N (default 2): a frame's first submissions go straight to the GPU |
| `BB_SUBMIT_LOCK` | =frame: a frame's last submission decoded under the lock |
| `BB_SUBMIT_MERGE` | =0: disable command buffer submit merging |
| `BB_TEXTURE_HELPER` | =0 / 1: spinning texture helper thread (default: with cores to spare) |
| `BB_THD_AUTH` | The Hunter's Dream account service URL |
| `BB_THD_P2P_ADDR` | our address for The Hunter's Dream peers (default: detected) |
| `BB_THD_RULESET` | The Hunter's Dream ruleset (default vanilla) |
| `BB_THD_SERVER` | The Hunter's Dream session service URL |
| `BB_THD_STUN` | =host[:port] / off: STUN server (default: the server's host on 3478) |
| `BB_THD_VERIFY_TLS` | =0: The Hunter's Dream TLS certificates not checked |
| `BB_THREAD_TOPOLOGY` | =1 / 0: hardware L3/CCD/Hybrid CPU topology scheduler |
| `BB_TILE_BIND_VRAM` | =0: tiled data read in place over the bus instead of from a VRAM copy |
| `BB_TORCH_FADEOUT_FRAMES` | 30 Hz frames for Torch PointLight smooth fade-out on unequip/hide (0..30; default 10 = 0.33 s matching equip fade-in) |
| `BB_TORCH_INSTANT_EXTINGUISH` | =0: keep vanilla floating flame & 1.0 s light fade-out after unequipping or hiding the Torch (default 1) |
| `BB_UFFD` | =0 / 1: Linux userfaultfd write tracking |
| `BB_UI_UPSCALE_CACHE_MB` | =N (16-1024): byte cap for GPU-upscaled UI texture cache (default 64 low-VRAM / 256 normal) |
| `BB_UNIFIED_PIPE` | =1 / 0: Unified 2-pipeline Native Vulkan mode (eliminates Stage A/B split, DrawPipe & Resolve0; auto when BB_DRAW_PIPE=0) |
| `BB_VA_RELAUNCH` | =0: disable Win32 VA-reservation conflict auto-relaunch |
| `BB_VELOMAP_16F` | =0: keep 8-bit velocity map instead of RGBA16F |
| `BB_VEL_CULL` | =0: disable Stage-A stationary object-velocity culling in Pass 0x2e (default 1) |
| `BB_VEL_CULL_EPS` | =float (default 0.008): 3x4 bone matrix delta threshold for stationary velocity culling |
| `BB_VFX_UI_BATCH` | =0: disable Stage-A VFX soft-particle, Scaleform 2D HUD & small-draw batching (default 1) |
| `BB_VFX_VRS` | =WxH: variable rate shading for transparent VFX draws |
| `BB_VK_RECORD_THREAD` | =0: Vulkan commands recorded on the calling thread |
| `BB_VK_RECORD_THREADS` | =N (1-8): Vulkan recording threads (default 2 from 8 hardware threads) |
| `BB_VK_SEGMENT_KB` | =N (default 64): recording segment size |
| `BB_VMA_BLOCK_MB` | =N (default 64): VMA block size |
| `BB_VMA_DEDICATED_MB` | =N (default 4): images from this size get dedicated memory |
| `BB_VRAM_IDLE_SECONDS` | =N (default 60): VRAM copies unused this long are given back |
| `BB_VRAM_LIMIT_MB` | =N: the driver's VRAM budget taken as at most N MiB |
| `BB_VRAM_PRESSURE_IDLE_SECONDS` | =N (default 10): under pressure, VRAM groups unused this long go |
| `BB_VRAM_PROMOTE_PERCENT` | =N (default 90): no new VRAM copies past this share of the budget |
| `BB_VSM_COMPUTE_BLUR` | =0: disable Pack #4 v2 Deferred Single-Wave Compute VSM blur batcher (ps_0f61fd27; default 1) |
| `BB_VSM_SHADOW_MEMO` | =0: disable Stage-A local VSM shadow map & Sample13Weight blur memoization (default 1) |
| `BB_VSM_STATIC_CACHE` | =0: disable static local-shadow cubemap cache |
| `BB_VS_INVARIANT` | =0: disable SPIR-V Invariant decoration on vertex outputs |
| `BB_VTX_IDX_DEDUP` | =0: disable Stage-B vertex/index buffer bind deduplication |
| `BB_WATER_GATE` | =0: disable water reflection pass gating optimization |
| `BB_WATER_WAVE_FULL` | =0: keep half-res water wave target instead of full-res |
| `BB_WIN32_CPU_SETS` | =0: disable Win32 SetThreadSelectedCpuSets topology pinning |
| `BB_WIN32_THREAD_BOOST` | =0 / 1: override Win32 thread priority boost |
| `BB_WINDOW_POLL_DELAY` | =1: fall back to legacy 2 ms SDL_Delay window polling instead of event-driven SDL_WaitEventTimeout (default 0) |
| `BB_WORK_RETIRED` | =0: the recording thread and fences do not wait for retired work |
| `BB_WRITE_TRACKING` | =1: force page write-tracking even with in-place memory |
| `BB_YEBIS_EOS_GUARD` | =0: disable Yebis2 EventWriteEos stall guard |

## Diagnostics (307)

Logs, dumps, traces, probes and experiments, for finding bugs. Most cost frame time; none is meant for playing.

| Variable | What it does |
|---|---|
| `BB_ALIGN_SUN_MOON` | =1/0: force-enable/disable experimental upstream Sun/Moon directional light alignment to visual skybox disc (default follows Insert debug toggle) |
| `BB_ARENA_VRAM_ONLY` | =1 (tests): the arena in VRAM only, as NVIDIA's sparse buffers |
| `BB_AUDIO_DUMP` | =dir: raw converted PCM per audio port |
| `BB_AUDIO_DUMP_GUEST` | =dir: raw PS4 guest PCM before downmix/HRTF per audio port |
| `BB_AUDIO_STATS` | set: audio port statistics |
| `BB_AUDIO_TRACE` | =1: Ajm instance configurations and jobs that fail |
| `BB_BAKE_CHECKPOINT` | =1: save incremental checkpoints during shader baking |
| `BB_BAKE_LOG_PSO` | =1: log each PSO compiled during boot shader bake |
| `BB_BAKE_SERIAL` | =1: bake shaders single-threaded for crash isolation |
| `BB_BARRIER_STATS` | =1: images whose subresource states cost the most |
| `BB_BBSC_PROBE` | =address: BBSC probe of that guest address |
| `BB_BLOOD_BOOST` | =N (1..16): replay each character blood splatter N times across sequential frames for rapid testing |
| `BB_BLOOD_DRENCH` | =N (1..3): 360-degree full-body spherical blood drench test on hit (16*N angles around Hunter) |
| `BB_BLOOD_TRACE` | =1: log PaintTarget blood splatter commands |
| `BB_BREADCRUMB_READS` | =1 / 0: breadcrumbs of T# and V# reads everywhere / nowhere (default: NVIDIA only) |
| `BB_BUFFER_STATS` | =1: how many frames behind the GPU is when a frame starts |
| `BB_CAMERA_FRAME_LOG` | set: projection of every G-buffer pass's camera with its GPU frame |
| `BB_CAMERA_INVERSE` | =own: motion vectors from the inverse of the view matrix instead of the game's stored one |
| `BB_CAMERA_LOG` | set: camera position every 100 ms |
| `BB_CAMERA_Y` | =up / down: force the camera's y direction for motion vectors |
| `BB_CAMLOG` | set: camera yaw when it changes (#325) |
| `BB_CAPTURE_DIR` | folder for frame captures (BB_CAPTURE_TRIGGER) |
| `BB_CAPTURE_TRIGGER` | =file: creating that file records the next frame for the frame analyzer |
| `BB_CE_STATS` | =1: what the constant engine's dumps feed |
| `BB_CE_WAIT_LOG` | set: constant engine waits that were not satisfied |
| `BB_CE_WATCH` | =hex address: constant RAM dumps and WRITE_DATA packets over that address |
| `BB_CHALICE_DEBUG` | =1: verbose request/response logging for the built-in Chalice Server |
| `BB_CLOTH_EXP` | =0/1/1.1/1.2: Native C++20 Cloth & Wind Engine mode at boot (1.2=XPBD [default], 0=classic Fixed-30, 1=Havok 1:1, 1.1=Local-Space FP64 Native FPS; also live-switchable in System -> Display / Insert) |
| `BB_CLOTH_EXP_MAX` | =idx: last active function index for gpu/cloth_exp/ bisection (default N-1) |
| `BB_CLOTH_EXP_MIN` | =idx: first active function index for gpu/cloth_exp/ bisection (default 0) |
| `BB_CLOTH_EXP_MODULES` | =mod,...: module prefix filter for gpu/cloth_exp/ bisection (default all) |
| `BB_CLOTH_SKIP_T` | =bitmask: skip Havok Cloth constraint/collision stages (bit 1..5=type1..5, bit 6=collide) for bisection (default 0) |
| `BB_CLOTH_STIFFNESS` | =value: cloth stiffness bound at any frame rate |
| `BB_CLOTH_TRACE` | =1: print 1 Hz Havok Cloth + Wind + per-stage displacement diagnostic telemetry to stdout (default 0) |
| `BB_CLOTH_WIND_OFF` | =1: zero SprjDirWind cloth forces for high-FPS tremor A/B bisection (default 0) |
| `BB_COOP_TRACE` | =1: enable verbose seamless co-op logging |
| `BB_COPY_SHADER_TRACE` | set: the copy shader's buffers every 2 s |
| `BB_CPU1_EXP` | =0/1/2: Legacy alias for BB_GAME_ENGINE |
| `BB_CPU1_EXP_MAX` | =idx: Legacy alias for BB_GAME_ENGINE_MAX |
| `BB_CPU1_EXP_MIN` | =idx: Legacy alias for BB_GAME_ENGINE_MIN |
| `BB_CPU1_EXP_MODULES` | =mod,...: Legacy alias for BB_GAME_ENGINE_MODULES |
| `BB_CPU1_XRAY` | =1: log CPU 1 ad-hoc GX draw breakdown |
| `BB_CSV_LOG` | =1: write per-frame .frames.csv and .readbacks.csv logs |
| `BB_CULL_LOG` | =1: log [BB-CULL] occlusion culling stats every 600 frames instead of once |
| `BB_DCB_STATS` | =1: structure of the graphics command buffers |
| `BB_DEBUG_MOTION` | =1: motion vectors blended over the picture |
| `BB_DIRECT_V1_MASK` | =hex: Direct Vulkan V1 sub-feature bitmask |
| `BB_DIRECT_V2_MASK` | =hex: Direct Vulkan V2 sub-feature bitmask |
| `BB_DIRECT_V3_MASK` | =hex: Direct Vulkan V3 sub-feature bitmask |
| `BB_DIRECT_V4_MASK` | =hex: Direct Vulkan V4 sub-feature bitmask |
| `BB_DIRECT_V5_MASK` | =hex: Direct Vulkan V5 sub-feature bitmask |
| `BB_DIRECT_V6_MASK` | =hex: Direct Vulkan V6 sub-feature bitmask |
| `BB_DIRECT_V7_MASK` | =hex: Direct Vulkan V7 sub-feature bitmask |
| `BB_DIRECT_VULKAN_MASK` | =hex: module bitmask selecting Direct Vulkan V1..V7 groups |
| `BB_DISPATCH_LOG` | =1: the shape of each kind of compute dispatch, once |
| `BB_DISPATCH_START_LOG` | set: dispatches with a nonzero thread group start |
| `BB_DISPLAY_WATCH` | set: every draw into a display buffer with its sizes and state |
| `BB_DISPLAY_WATCH_TARGET` | =hex address: also every draw into that color target |
| `BB_DRAW_DESC` | =1: log draw descriptor details in command processor |
| `BB_DRAW_WATCH` | =1: draws whose viewport, targets or textures differ from the previous frame's |
| `BB_DRAW_WATCH_TEXTURES` | set: BB_DRAW_WATCH also lists bound textures |
| `BB_DUMP_DIR` | =dir: where upscaler dumps go (default out/dump) |
| `BB_DUMP_EVERY` | set: dump every frame while the trigger file exists |
| `BB_DUMP_FRAMES` | =N: frames per upscaler dump (default 8) |
| `BB_DUMP_GOT` | =offset: which host function a guest GOT slot calls |
| `BB_DUMP_ONLY` | =name,name: dump only those upscaler images |
| `BB_DUMP_SHADERS` | =1: translated shader programs written to the dump folder |
| `BB_DUMP_TRIGGER` | =file: creating it dumps the upscaler's inputs and outputs |
| `BB_DYNAMIC_STATE_ALWAYS` | =1: all dynamic state set again at every draw |
| `BB_DYNSTATE_CHECK` | =1: the scissor each command buffer really has, and who set it |
| `BB_DYN_SHADOW_CASTER_MASK` | Override local shadow drawMask64 low bits in Enhanced mode (default 0x6 = CSM/VSM) |
| `BB_DYN_SHADOW_DUMP` | =1: periodically log visible point lights and dynamic shadow promotion decisions every 3 seconds |
| `BB_EXPERIMENT_CYCLE` | =bits,bits,...:seconds: the experiment bits step through the list, over and over (test builds) |
| `BB_EXPORT_RECIPES` | =1: export shader recipes during prewarm |
| `BB_EXP_BARRIER_ALL` | set (experiment): a full memory barrier before every draw and dispatch |
| `BB_EXP_BARRIER_TARGET` | =hex address (experiment): a full barrier before each draw into that target |
| `BB_EXP_CONSTRAM_FINISH` | =1 (experiment): every constant RAM dump waits for all earlier GPU work |
| `BB_EXP_DMA_UNTRACKED` | set (experiment): stages reading memory through pointers count as unlisted reads |
| `BB_EXP_FINISH_BEFORE_TARGET` | =hex address (experiment): the GPU finishes everything before a draw into that target |
| `BB_EXP_FINISH_FRAMES` | set (experiment): the GPU finishes each frame before the next |
| `BB_EXP_FLIP_FINISH` | set (experiment): the flip is signalled once the GPU has run the frame |
| `BB_EXP_FLIP_LAG` | set (experiment): at most one frame in flight |
| `BB_EXP_NO_MEMORY_HOOKS` | set (experiment): no guest hooks for GPU allocations and copies |
| `BB_EXP_NO_STREAM` | set (experiment): nothing goes through the stream buffer |
| `BB_EXP_PAGED_IN_PLACE` | =1 (experiment): paged buffers bound in place |
| `BB_EXP_TRANSIT_TARGET` | =hex address (experiment): that target goes through TransferSrcOptimal |
| `BB_FAST_SELECT_VERIFY` | =1: cross-check fast pipeline selection against full lookup |
| `BB_FENCE_DELAY_TEST` | =1 (test): every 200th fence comes 80 ms late |
| `BB_FILE_TRACE` | =1: every guest path the game opens or checks (mods, missing files) |
| `BB_FINAL_DUMP_TRIGGER` | =file: creating it saves the presented frame |
| `BB_FORCE_PREPARE` | =1: bypass incremental boot-linked.bin cache and re-run prepare/link |
| `BB_FPS_PRINT` | =1: the present rate every 5 s, without BB_FRAME_STATS's cost |
| `BB_FRAME_DT_SMOOTH` | =a (0..1): the game's frame step follows the measured frame time smoothed by a |
| `BB_FRAME_GEN_ONLY` | set: only the generated frames are shown |
| `BB_FRAME_LOG` | =path (with BB_FRAME_STATS): one line per flip |
| `BB_FREE_CHECK` | =1: guest heap corruption diagnostic around the free list |
| `BB_FSR4_PROFILE` | =1: FSR 4.1.1 GPU time per pass every 300 frames |
| `BB_FSR4_STATS` | =1: driver statistics of every FSR 4 pass (fsr4-bench --stats) |
| `BB_FUSE_GAMMA_PASS` | =0: disable Pack #2 Pass Fusion of ps_38d65b32 display gamma LUT into Presenter EncodePass |
| `BB_GAME_ASSERT_STOP` | =1: the game's known harmless asserts stop it, as before |
| `BB_GAME_ENGINE_MAX` | =idx: last active function index for gpu/game_engine/ bisection (default N-1) |
| `BB_GAME_ENGINE_MIN` | =idx: first active function index for gpu/game_engine/ bisection (default 0) |
| `BB_GAME_ENGINE_MODULES` | =mod,...: module prefix filter for gpu/game_engine/ bisection (default all) |
| `BB_GAME_HUGE` | =0 (tests): no huge pages for the game's image |
| `BB_GAME_MENU_TRACE` | =1: how often the game asks for the port's menu texts |
| `BB_GAME_PROFILE` | =none: no game profile (hooks, fixes), the plain runtime |
| `BB_GARLIC_VRAM_RANGE` | =begin:end: VRAM copies only for guest addresses in that range |
| `BB_GHOST_TRACE` | =1: log ghost/suspect draws for debugging |
| `BB_GNM_CENSUS` | =1: calls per Gnm function, printed |
| `BB_GNM_CENSUS_FILE` | =path: every Gnm function's total calls written there |
| `BB_GNM_CENSUS_RANGE` | =first:last: census only for those table indices (bisecting) |
| `BB_GNM_NATIVE_ONLY` | =1: native Gnm observers without checksum analysis |
| `BB_GNM_OBSERVE` | =1: submitted command buffers checked against the hooked API calls' packets |
| `BB_GNM_RACE_STACKS` | =1: call stacks of racing Gnm command buffer writers |
| `BB_GNM_TRACE` | =offset[:count]: arguments, caller and packets of that Gnm function |
| `BB_GNM_WRITES_TRACE` | =1: recent Gnm builders overlapping a bad submitted buffer |
| `BB_GPU_LOG` | =trace / debug / info / warning / error: GPU layer log level |
| `BB_GPU_PROFILE_DRAWS` | =1: the GPU profiler times every draw |
| `BB_GPU_SKIN_LOG` | =0 / 1: Enable verbose 5s periodic [VkGpuSkinning] diagnostic logs in Active mode (0=off [default], 1=on) |
| `BB_GPU_WRITE_WATCH` | =hex address: GPU writes noted over the 64 KiB page holding it |
| `BB_GUEST_HOOK_TRAPS` | =1: guest hooks stay int3 traps instead of native detours |
| `BB_GUEST_WHOLE_CHUNKS` | =1 (tests): as if offset mappings failed (the NVIDIA path) |
| `BB_GX_BISECT_IGNORE` | =1: ignore persisted GX bisector settings from ini |
| `BB_GX_SKIP_MAX` | =N: upper bound for native GX draw skip bisection |
| `BB_GX_SKIP_MIN` | =N: lower bound for native GX draw skip bisection |
| `BB_GX_SKIP_MODS` | =03,04,05,06,07: optional module filter restricting BB_GX_SKIP_MIN..MAX so core 01/02 stay intact |
| `BB_HAVOK_EXTRA_WORKERS` | =0..2: Extra PC Havok worker threads beyond PS4 5 (default 0; max 7 workers / 8 total threads = hkpMultithreadedSimulation 8-slot cap) |
| `BB_HDR_DEBUG` | =1: enable live HDR10 nit heatmap & mode status overlay |
| `BB_HEAP_HOOKS` | =0 (bisecting): the heap's ranges not reported |
| `BB_HEAP_SITES` | =1: the game's malloc replacement sites |
| `BB_HLE_OFF` | =mask (experiment): 1 image copy, 2 metadata clear, 4 image clear run as real shaders |
| `BB_HLE_STATS` | set: how often the compute shader substitutions fire |
| `BB_HOST_ONLY` | =phys,... (experiment): those direct allocations in host memory only |
| `BB_HOTKEY_TRACE` | =1: trace gameplay hotkey triggers |
| `BB_HUD_DX` | =f: another HUD shift |
| `BB_HUD_FILE` | =path: write live frame telemetry HUD output to file |
| `BB_IMAGE_CLEAR_LOG` | =1: why an image clear went to the real shader, once per reason |
| `BB_IMAGE_COPY_LOG` | set: also why a large copy shader was not substituted |
| `BB_IMAGE_SYNC_LOG` | set: images refreshed most per 5 s, with their flags |
| `BB_IMAGE_WATCH` | =address: what happens to the image at that address |
| `BB_IME_TEXT` | =text: the on-screen keyboard answers with that text at once (tests) |
| `BB_INPLACE_READ_CHECK` | =1: checks of the GPU's in-place reads of game memory |
| `BB_LABEL_TRAP` | =1 / 2: with BB_FREE_CHECK, read-only label pages first |
| `BB_LANG_TABLES` | set: the sell regions' language tables (#269) |
| `BB_LAYER_PAGED` | =0 (tests): huge bindings cut in place instead of the page table |
| `BB_LAYER_PAGED_STATS` | set: paged bindings per shader every 5 s |
| `BB_LAYER_PROBE` | =1: GPU writes kept in place because the CPU once wrote the block |
| `BB_LAYER_VERIFY` | =1 / 2: verify the layer's mirrors (2: also those a paged binding reads) |
| `BB_LAYER_WATCH_HOT` | =1 (experiment): often written blocks watched and uploaded after every write |
| `BB_LAYER_WRITE_LOG` | set: large GPU writes kept in place, and the images near them |
| `BB_LIGHT_TILE_BATCH_LOG` | =1: log 5-second Stage-A local-light tile batcher telemetry |
| `BB_LIST_UNRESOLVED` | =1 (porting another game): every unresolved import, once |
| `BB_LOG_APPEND` | =1: append to existing log file across restarts |
| `BB_LOG_CAMERA_FOLLOW` | =1: log camera follow physics telemetry |
| `BB_LOG_FILE` | =path: override bbcoop/gpu log file path |
| `BB_LOG_LEVEL` | =trace/debug/info/warning/error: set log verbosity level |
| `BB_LOW_INFO_TEST` | set: test of the memory queries for the game's statics (#282) |
| `BB_MAIN_XRAY` | =1: enable deep main-thread & GXWorkerTaskPool diagnostic probes; =0: disable F9 CPU 1 X-Ray |
| `BB_MEMORY_LOCK_REPORT_MS` | =N (default 20, 0 off): memory map lock holds longer than this, with the code |
| `BB_MENU_KEYS_FILE` | =file (scripted tests): menu key tokens read from it |
| `BB_MENU_POINTER_FILE` | =file (tests): menu pointer moves and clicks read from it |
| `BB_MENU_POINTER_LOG` | =1: the signals of the in-menu check, with every change |
| `BB_MOD_TRACE` | =1: every file a mod replaces |
| `BB_MOTION_SELECT_LOG` | =1: each G-buffer vertex shader once with the motion vector selection |
| `BB_MSG_TRACE` | =1: the game's text lookups per 2 s by category (#255) |
| `BB_MT_STATS` | =1: [BB-MT] 600-frame secondary command buffer summaries and bail samples |
| `BB_NATIVE_SHADER_MAX` | =0..118: upper index bound for native SPIR-V shader bisection |
| `BB_NATIVE_SHADER_MIN` | =0..118: lower index bound for native SPIR-V shader bisection |
| `BB_NATIVE_SHADER_SKIP` | =hex_list: comma-separated hashes to skip native GLSL replacement |
| `BB_NATIVE_SHADER_SKIP_MAX` | =0..118: upper index bound to skip in native SPIR-V shader registry |
| `BB_NATIVE_SHADER_SKIP_MIN` | =0..118: lower index bound to skip in native SPIR-V shader registry |
| `BB_NATIVE_STREAM_MASK` | =0xFF: Stage 5 NativeStream sub-feature bitmask (0x01 BeginRP, 0x02 SrvFast, 0x04 SmpFast, 0x08 DynDelta, 0x10 BatchOvr, 0x20 ReuseVB, 0x40 RawPm4Intern, 0x80 SteadyPassMemo; default 0xFF) |
| `BB_NATIVE_STREAM_SHADOW` | =1: Stage 5 shadow parity & specSkip verification audit (default 0) |
| `BB_NATIVE_VK_MASK` | =hex: Native Vulkan resource bitmask (bit 0 = N1 buffers, bit 1 = N2 textures) |
| `BB_NET_GEN` | network module generation selector (legacy compatibility) |
| `BB_NULL_GPU` | =1: no GPU work at all (tests) |
| `BB_OBJECT_MOTION_ALL` | =1: the old broad object motion selection (A/B) |
| `BB_OCCLUSION_READ_TRACE` | =1: the game's occlusion result reads |
| `BB_OCCLUSION_SAMPLES` | =N: samples the game read, for N queries |
| `BB_OCCLUSION_TRACE` | =N: the first N occlusion events with frame and render pass |
| `BB_PAD_CLOCK` | =wall: pad timestamps from the wall clock, as before |
| `BB_PAD_FILE` | =file: scripted pad input for automated runs |
| `BB_PAD_RECORD` | =file: F9 starts and stops recording the pad state into it |
| `BB_PAD_REPLAY` | =file: plays a BB_PAD_RECORD recording |
| `BB_PAD_TAP_TEST` | =ms: the right stick fully right for that long (#325) |
| `BB_PAD_TRACE` | =1 / 2: gamepad buttons and touches as read (2: every sample) |
| `BB_PAD_VIBRATION_LOG` | =1: log each controller rumble request (large/small motor) and SDL result |
| `BB_PASS_BREAK_TRACE` | =1: what ended each render pass |
| `BB_PASS_DUMP` | =addr,...: rows of those render targets at each display pass (with BB_PASS_DUMP_TRIGGER) |
| `BB_PASS_DUMP_AT` | =hex address: BB_PASS_DUMP's images also before the first draw into that target |
| `BB_PASS_DUMP_STEP` | =N (default 8): BB_PASS_DUMP every Nth row |
| `BB_PASS_DUMP_TRIGGER` | =file: creating it starts BB_PASS_DUMP |
| `BB_PIN_CLEAR_LOG` | set: large releases of GPU-pinned memory that were cleared |
| `BB_PIPE_VERIFY` | =N: verify the draw pipe's results every Nth frame |
| `BB_PM4_PREFLIGHT` | =1: enable PM4 command stream preflight validation |
| `BB_PM4_SELFTEST` | =1: tests of command processor packets Bloodborne never sends |
| `BB_PM4_SELFTEST_STEPS` | =mask: the self test steps to run |
| `BB_POSTFX_LOG` | =1: log NativePostFX pass execution details |
| `BB_PRESENT_DUMP_COUNT` | =N: BB_PRESENT_DUMP_TRIGGER saves N consecutive frames |
| `BB_PRESENT_DUMP_TRIGGER` | =file: creating it saves the presented frame with the UI |
| `BB_PRESET_FILE` | =file: 'preset [output [upscaler [aspect [aa_mode]]]]' read about once a second (scripted tests) |
| `BB_PRODUCER_CHECK` | =1: command producer checks (the launcher's crash diagnostics) |
| `BB_PROMPT_TRACE` | =1: key guide icon textures found for button prompts |
| `BB_READBACK_LOG` | =path: the newest GPU-written bindings behind readbacks |
| `BB_RECIPE_CAPTURE` | =0: disable automatic runtime shader recipe capture |
| `BB_RECIPE_CAPTURE_PATH` | =path: custom output path for captured .bbrc recipes |
| `BB_RECORDER_TRACE` | =1: most frequent command buffer callers every 2000 calls |
| `BB_REMO_TRACE` | =1: log per-frame cutscene (SprjRemo/Fade/ToneMap/pacer) state transitions to stdout |
| `BB_RESIDENCY_MIX` | =1 / 2: bindings per kind every 2 s |
| `BB_RESIDENCY_REPORT` | =file: when it appears, blocks bound in place and why they have no VRAM copy |
| `BB_RESIDENCY_VRAM_LIMIT_MB` | =N (tests): pretend VRAM ends at N MiB |
| `BB_RES_STATS` | =1: where bound shaders read their resource descriptors from |
| `BB_RE_ADVANCE` | =1: probe of Scaleform's MovieImpl::Advance |
| `BB_RE_ANALOG` | =1: probe of the analog getter |
| `BB_RE_CAMERA` | =1: camera probe |
| `BB_RE_CAMSTICK` | =1: probe of the camera stick getter |
| `BB_RE_CAM_ADD` | =radians: turns the camera by that much (probe) |
| `BB_RE_ENTRY` | =offset,...: entry probes at those guest offsets |
| `BB_RE_VIEWPORT` | =1: the game's viewport calls |
| `BB_RE_WATCH` | =offset: hardware watchpoint on that guest offset |
| `BB_RE_WATCH_ADDR` | =address: hardware watchpoint on that address |
| `BB_RE_WATCH_AT` | =N (default 3000): watchpoint set after that many pad reads |
| `BB_RE_WATCH_CAMANGLE` | =1: watch who writes the camera angle |
| `BB_RE_WATCH_CAMIN` | =1: watchpoint on the camera input |
| `BB_RE_WATCH_CAMSTATE` | =1: watch who reads the camera's aspect ratio |
| `BB_RE_WATCH_FILE` | =file: watch the hex address written in it once it appears |
| `BB_RE_WATCH_FOLLOW` | =N: follow the watched bytes through host copies N times |
| `BB_RE_WATCH_INDEX` | =N (default 62): virtual input index for BB_RE_WATCH_VIRTUAL |
| `BB_RE_WATCH_VIRTUAL` | =1: watchpoint on the virtual right stick X |
| `BB_RE_ZERO_VIRTUAL` | =1: virtual inputs fed from the right stick's X get 0 |
| `BB_RING_REASONS` | set: why small read-only bindings were not copied, per 5 s |
| `BB_RT_CUTOUT_OPAQUE` | =1: treat alpha-cutout candidates as opaque in RT shadow passes (bisects any-hit bindless cost) |
| `BB_RT_GI_AO_DARKEN` | =0: disable multiplicative RTAO crevice darkening in rt_gi_composite.frag |
| `BB_RT_GI_ATROUS` | =0: bypass spatial A-Trous filtering in RT-GI denoiser |
| `BB_RT_GI_PIPELINE_STATS` | =1: log VK_KHR_pipeline_executable_properties register/spill statistics for RT-GI compute pipelines |
| `BB_RT_GI_TEMPORAL` | =0: disable temporal accumulation in RT-GI denoiser |
| `BB_RT_GI_TRACE` | =0: run rt_gi_trace.comp without firing rayQueryEXT (bisects shading vs BVH cost) |
| `BB_RT_LOCAL_MAX_RAYS` | =1..2: override max local RT shadow rays per active pixel at runtime |
| `BB_RT_LOCAL_TRACE` | =0: run rt_shadows_local.comp cluster loop without firing rayQueryEXT (bisects shading vs BVH cost) |
| `BB_RT_MOON_HYBRID` | =0/1 (default 1): enable Hybrid CSM Moon pre-classification before Moon RT rays |
| `BB_RT_MOON_TRACE` | =0: run rt_shadows_moon.comp without firing rayQueryEXT |
| `BB_RT_OMM` | =0: disable VK_EXT_opacity_micromap hardware alpha-cutout acceleration for A/B benchmarking (default 1 when supported) |
| `BB_RT_PIPELINE_STATS` | =1: log VK_KHR_pipeline_executable_properties register/spill statistics for RT shadow compute pipelines |
| `BB_RT_REFL_FULLRES` | =1: trace full-resolution primary reflection rays instead of 2x1 checkerboard |
| `BB_RT_REFL_HYBRID` | =0 / 1: override Hybrid SSR+RT mode in RT Reflections (0=Full RT, 1=Hybrid SSR+RT) |
| `BB_RT_REFL_PIPELINE_STATS` | =1: log VK_KHR_pipeline_executable_properties register/spill statistics for RT reflection compute pipelines |
| `BB_RT_REFL_TRACE` | =0: run rt_refl_trace.comp without firing rayQueryEXT (bisects shading/SSR vs BVH cost) |
| `BB_SAMPLE_ALL` | =1: every sampled address as module+offset |
| `BB_SAMPLE_RANGE` | =lo-hi: guest offsets the sampler reports |
| `BB_SAMPLE_REPORT_SECONDS` | =N: thread samples every N seconds |
| `BB_SAMPLE_THREAD` | =name: where that thread runs, sampled |
| `BB_SAVE_TRACE` | =1: every operation on save files |
| `BB_SCENE_DEBUG` | =file: when it appears, where the scene image is accessed |
| `BB_SCENE_STENCIL_BITS` | =1 (tests): the eight-draw stencil reconstruction |
| `BB_SECTIONS` | =1: timing of the draw recording thread's sections |
| `BB_SEQUENCE_DUMP_TRIGGER` | =file: creating it saves the next images shown (frame generation checks) |
| `BB_SHADER_CAPTURE` | =dir: shader inputs captured there |
| `BB_SKIP_PS` | =hash,...: draws with these pixel shaders left out |
| `BB_SLOW_BIND_LOG` | =microseconds: image memory binds slower than this |
| `BB_SPIRV_VAL` | =1: run spirv-val validation on recompiled shaders |
| `BB_STALL_REPORT` | =0: no report when the queues stop making progress |
| `BB_STALL_THREADS` | =0: a stall report covers the command thread only |
| `BB_TAA_DIAGNOSTICS` | set: TAA diagnostic image dumps |
| `BB_TEST_VPAD` | =1 (tests): a virtual Xbox-like gamepad |
| `BB_THD_TRACE` | =1: every The Hunter's Dream datagram and callback |
| `BB_TICK_LOG` | set: ranges marked written by the GPU most often, per 5 s |
| `BB_TILE_BACK_LOG` | set: which shader a 'Tile back' line is for |
| `BB_TIMELINE` | =file: a timeline of frames on their way to the GPU |
| `BB_TIMELINE_START` | =seconds (default 30): BB_TIMELINE starts recording this late |
| `BB_TLS_WATCH` | =offset: who writes that static TLS variable of the main thread |
| `BB_TOGGLE_FILE` | =file: experiment bits re-read every 250 ms |
| `BB_TOYPAD_FILE` | =path: custom ToyPad/item list file for God Menu |
| `BB_TOYPAD_NAMES` | =path: custom item names file for God Menu |
| `BB_TRACE_ADDR` | =addr:size: that range traced from the start (with BB_TRACE_SIZE) |
| `BB_TRACE_CB` | =hash: how that shader's constant buffers were bound |
| `BB_TRACE_CB_LIST` | =hash,...: BB_TRACE_CB for several shaders |
| `BB_TRACE_FRAMES` | =N (seconds, 5..120): auto-record a per-frame JSON frametime trace into logs/frametime_*.json once gameplay starts |
| `BB_TRACE_GPU_INPUTS` | =vs hash: the traced draw's buffer ranges, dumped at the display pass |
| `BB_TRACE_PIPELINE` | =vs hash: that draw's pipeline handle and push data |
| `BB_TRACE_SEMA` | set: blocking semaphore waits (deadlocks) |
| `BB_TRACE_SHADER` | =vs hash: that draw's counts and streams once a second |
| `BB_TRACE_SIZE` | =bytes: bindings over GPU-written buffers of that size, counted |
| `BB_TRACE_VERTEX_DATA` | set (with BB_TRACE_SHADER): the stream bytes whenever they change |
| `BB_UI_DRAWS` | =file: while it exists, one frame's UI draws (another aspect ratio, or the upscaler's UI phase) logged with their targets, stencil, blend, clip rects and redirection |
| `BB_UI_INTERP_DEBUG` | =1: print Scaleform UI interpolation summary counters on exit |
| `BB_UI_TEXTURE_LOG` | =file: when it appears, the textures the UI binds over the next 2 s |
| `BB_UI_TRACE` | set: draws of frames that ended without the output-size UI |
| `BB_UI_TRIGGER_VS` | =hex hash: the vertex shader that starts the UI phase |
| `BB_UPSCALE_BEFORE_CS` | =hex hash: upscale before that compute shader |
| `BB_VEL_CULL_LOG` | =1: log periodic Stage-A stationary object-velocity culling telemetry |
| `BB_VERBOSE_RUNTIME` | =1: log every PS4 semaphore, guest thread, and repeated save mount |
| `BB_VERBOSE_STATS` | =1: enable verbose periodic GPU/cache statistics logging |
| `BB_VFX_UI_BATCH_LOG` | =1: log periodic Stage-A VFX/UI small-draw batcher telemetry |
| `BB_VK_MARKERS` | =1: the game's debug labels as Vulkan markers |
| `BB_VK_VALIDATION` | =1: Vulkan validation layers |
| `BB_VK_VALIDATION_SYNC` | =1: Vulkan synchronization validation |
| `BB_VRAM_ACCESS_TRAP` | set: blocks moved to VRAM are closed to the CPU |
| `BB_VRAM_TRAP_RANGE` | =addr:size: BB_VRAM_ACCESS_TRAP only over that range |
| `BB_VSM_SHADOW_MEMO_LOG` | =1: log 5-second Stage-A VSM shadow memoization telemetry |
| `BB_WAIT_LOG` | =file: the game's kernel waits written there |
| `BB_WAIT_PROFILE` | =1: record guest call sites of mutex/cond/sema waits in the log |
| `BB_WAIT_TRACE` | =1: where the time waiting for GPU ticks goes |
| `BB_WARN_META_TEXTURE` | set: warn about textures read from metadata memory |
| `BB_WATCH` | =addr:size: what the translator reads from that range |
| `BB_WRITE_LOG` | =1: GPU writes to guest memory near a fault |
| `BB_WRITE_VERIFY` | =1: page protection to catch writes nothing announced |
| `BB_ZERO_SCAN` | =seconds: that long after the first mapping, how much direct memory is zero |

## Internal (39)

Passed between the launchers, run.py / run.sh and the game. Not meant to be set by hand.

| Variable | What it does |
|---|---|
| `BB_BAKE_BOOTUI` | =1: report boot shader bake progress to splash UI |
| `BB_BOOT_BAKE_CHILD` | =1: internal marker for Win32 isolated boot-bake child process |
| `BB_BUNDLED_VK_DRIVER_FILES` | the package's own Vulkan driver manifests (set by the launcher) |
| `BB_CLIENT_VERSION` | the online client's name for the server (bbport VERSION, set by run.py) |
| `BB_CRASH_SHM_FILE` | POSIX shared-memory file path for the out-of-process crash black-box watcher (set by run.sh) |
| `BB_CRASH_SHM_NAME` | shared-memory name for the out-of-process crash black-box watcher (set by launcher) |
| `BB_DATA_DIR` | the port's data folder (set by run.py) |
| `BB_DLC_DIR` | =path: DLC content folder passed by launcher/run.py |
| `BB_FSR411_OUT` | where the launcher's FSR 4.1.1 build puts its assets |
| `BB_FSR4CAP_CLEAN` | =1: the FSR 4.1.1 build removes its work folder afterwards (set by the launcher) |
| `BB_FSR4CAP_TOOLS` | the FSR 4.1.1 build's tools folder (set by the launcher) |
| `BB_FSR4CAP_WORK` | the FSR 4.1.1 build's work folder (set by the launcher) |
| `BB_GPU_USER_DIR` | the user folder as the GPU library and the online module see it (set by the runtime) |
| `BB_IMAGE_SHAPES` | the package's image shapes list for spare images (set by run.py) |
| `BB_INTERNAL_HEIGHT` | the game's internal screen height (default 1080; set by run.py) |
| `BB_INTERNAL_WIDTH` | the game's internal screen width (default 1920; set by run.py) |
| `BB_LIVE_RES` | =1: render resolution changes live (set by run.py) |
| `BB_LOG_TIMESTAMPS` | =1: wrapper already adds millisecond timestamps to every log line |
| `BB_MANIFEST_SHADERS_DIR` | =path: pre-extracted shader manifest directory |
| `BB_MODS_CONFIG` | the mods list (default <data>/mods.json) |
| `BB_MODS_DIR` | the folder of enabled mods' files (set by run.py) |
| `BB_MONITOR_SIZE` | =WxH: the monitor's size the startup patch was made for (set by the launcher) |
| `BB_OUTPUT_RES` | =WxH: the output the startup patch was made for (set by run.py) |
| `BB_PATCHES_CONFIG` | the patch choice file (default <data>/patches.json) |
| `BB_PATCHES_DIR` | the patches folder (default <data>/patches) |
| `BB_PATCH_DIR` | =path: game update/patch directory for shader baker |
| `BB_PREBUILT` | =1: packaged build, run.sh builds nothing (set by the AppImage) |
| `BB_PROBE` | path of bb-probe for run.py |
| `BB_RECIPE_CATALOG` | explicit path to shader_recipes.bbrc catalog (set by RecompLauncher / scripts) |
| `BB_RELEASE_TAG` | =tag: override GitHub release tag in updater |
| `BB_SHADER_GAME_DIR` | the game's files the shader recipes' programs come from (set by run.py) |
| `BB_SHADER_RECIPES` | the shader recipes pack (set by run.py) |
| `BB_SHADNET_SERVER_KEY` | =key: ShadNet co-op server auth key |
| `BB_SKIP_NETWORK_CHOICE` | =1: no online choice at start (the launcher's) |
| `BB_STALL_THREADS_DONE` | set by the port once all threads were reported |
| `BB_TIMEOUT` | =seconds: run.py stops the game after this long (tests) |
| `BB_USER_DIR` | the user folder (saves, settings; set by run.py) |
| `BB_VA_RELAUNCH_COUNT` | =N: internal Win32 VA-conflict relaunch retry counter |
| `BB_VBLANK_HZ` | =N (default 60, 0: 480): the guest vblank rate (1000 for uncapped; set by run.py) |

## Build (10)

Read by the build and packaging scripts only.

| Variable | What it does |
|---|---|
| `BB_FSR4CAP_FP8` | =1: also the FP8 FSR 4.1.1 variant through Proton's emulation; 0: never |
| `BB_FSR4CAP_ON_HOST` | set: the FSR 4.1.1 capture runs without systemd-run |
| `BB_FSR4CAP_RUNNER` | =steam: the FSR 4.1.1 capture uses Steam's runtime |
| `BB_FSR4CAP_SPOOF` | =0: the FSR 4.1.1 capture does not present an RDNA4 GPU to AMD's DLL |
| `BB_FSR4_TIERS` | FSR 4 v07 asset tiers to download (tools/fetch_fsr4_assets.sh) |
| `BB_IN_NIX_SHELL` | internal to run.sh: already inside the nix shell |
| `BB_LTO` | =1: link-time optimization (packaging) |
| `BB_PGO` | =generate / use: profile-guided optimization (CMake option) |
| `BB_PGO_DIR` | the PGO profile folder (CMake option) |
| `BB_WIN_FAST_CACHE` | =1: reuse cached Win32 staging artifacts during packaging |
