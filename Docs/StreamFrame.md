# Galaxy XR Driver: Setup and Image Processing

A standalone SteamVR vendor driver for the Samsung Galaxy XR over Steam Link / vrlink. It does three things:

- **Identity.** The headset and controllers show up in SteamVR as what they are: Galaxy XR model name, icons, official controller models and bindings.
- **Controllers.** Corrected grip origin and pose components, plus Kalman filtering for controller motion during valid tracking.
- **Image processing.** Color, sharpening, anti-aliasing and distortion correction applied to the streamed frames right before the driver encodes them.

Image processing settings apply live within about a second. Identity, input profile, resolution and quality need a SteamVR restart.

Settings layout (2026-11-01): Driver Settings owns headset identity and controller tracking; Image Settings owns Render Resolution, Stream Quality, Image Processing, Optical Flow and encoder tuning. Only top-level cards collapse; nested groups do not.

**App Settings > Advanced > Advanced Mode** reveals advanced controls. Other advanced values are preserved while hidden.

**Show retired experiments**, available under App Settings > Advanced, exposes Controller Experiments (Retired) on Driver Settings and Image Experiments (Retired) on Image Settings while Advanced Mode is on. It changes visibility only. Retired values can remain active while hidden. Both cards expose the same existing field-retired reset subset across both pages; the reset does not reset every retired setting. Old setting links redirect to their new pages without enabling prerequisites.

**App Settings --> Advanced --> Debug Mode** enables the separate Debug tab after driver installation, independently of Advanced Mode. It defaults off and is stored in the driver settings. Debug groups use non-collapsible **Image Processing**, **Controllers**, and **Encoder** labels, each with a collapsible Diagnostics container. Turning Debug Mode off hides the tab and stops its ramp bar, gaze ring, hitch diagnostics, pose logs/bursts, encoder debug overlay, and verbose encoder logging. Individual diagnostic selections are kept for the next time it is enabled. Black-point correction, HEVC level compatibility, headroom, frame rate and bitrate tuning remain active. The Steam Link Debug Overlay request requires a SteamVR restart and reconnect; Debug Mode OFF also overrides an expert `debugRegionColoring` key. Distortion calibration tools and retired experiments remain in their existing tabs.

Saved settings and their defaults apply on the first driver start after installation; no toggle cycle is needed. Missing JSON keys use the driver's defaults. Encoder options are published before the first encoder is created, and explicit advanced VRLink overrides are reapplied after profile, stream and resolution settings. Opening a GUI page preserves saved tuning, including values that fall between slider steps. Image processing follows the Image Enhancements master; the SDR 10-bit baseline is independent of it (see below).

Encoder restore (2026-09-30): **Image Settings --> Encoder --> Restore Steam Link encoder behaviour** saves NVENC Tap OFF while retaining every custom tuning value. Close SteamVR completely before restoring; the next driver process starts without installing the NVENC hook. The action backs up `settings.json` and changes only `streamFrame.nvencTap`. Stream quality, bandwidth, resolution, 10-bit requests, image settings, profiles, app preferences and the SteamVR ownership journal are kept. It restores Steam Link's NVIDIA API requests for your selected stream configuration, rather than a factory streaming profile. The Companion can be closed after saving.

OFF skips encoder overrides, preset/capability probes, QP maps and post-pack pixel processing. An already-hooked process can retain applied parameters; an already-upgraded encoder needs its API adapter until destroyed. The page distinguishes **OFF saved**, **restart required**, and **OFF confirmed** using the current process ID, driver version, diagnostic heartbeat, registered DLL path and configuration path. Old or incomplete runtime output cannot confirm OFF. **Restore defaults** still restores the Companion's fresh-install settings, including Tap ON. Stored tuning becomes active again if Tap is enabled and SteamVR restarted.

For an OFF comparison, keep the same stream settings and scene, record the loaded DLL path/version/SHA-256, save Tap OFF, close SteamVR completely, and collect new `vrserver.txt`, `driver_vrlink.txt`, `info.json` and `diagnostic.json` from the next process. Require the fresh runtime to report Tap disabled and no installed hook. Production-shim tests prove parameter pass-through; they do not prove headset picture quality or latency.

Setup encoder lifecycle (2026-09-26): first installation and installation after a completed uninstall use the reference NVENC defaults: Tap, automatic HEVC level, bitrate scaling and preset merge on; Force CBR is off in every codec row by default since 2026-10-23, turn it on if it helps; the Lifted-Blacks Fix is off by default in every codec, turn it on only if the headset lifts blacks; preset Auto, two-frame VBV, keyframe scale 2, 90 fps budgeting and multi-engine split on in every codec row. Native identity starts on. Direct upgrades preserve saved choices, including native identity off and custom encoder values. Hitch diagnostics remain off and the SDR 10-bit baseline defaults On; an explicitly saved Off is preserved. Encoder toggles and reset arrows use this package's defaults even when an older `info.json` remains. A file read started before a newer save cannot replace that edit with stale settings.

Video codec (2026-10-16): **HEVC**, **H.264**, and **AV1** use the selected NVENC configuration. H.264 selects the client-compatible High profile with 8-bit input; this is a profile restriction, not a claim that every NVIDIA GPU lacks 10-bit H.264. Non-HEVC streams need the Steam Link client Codecs Support patch. Codec/API initialization failures are returned directly, with no pristine HEVC retry. AV1's API upgrade is independent of Split-Frame. Selecting H.264 turns the SDR 10-bit baseline off and keeps its toggle disabled until another codec is selected; H.264 cannot carry a 10-bit stream. Requires a SteamVR restart. The codec selector is disabled while SteamVR is running and until a fresh runtime check confirms it is stopped (2026-10-19): close SteamVR completely to switch codecs; the saved choice applies at the next SteamVR session.

Tile width authority (2026-10-16; H.264 class updated 2026-10-17): the driver writes the entered Tile Width exactly for every codec — codec choices never cap it. Each codec keeps optimized defaults (HEVC 1536/350, H.264 1024/500, AV1 1536/280), applied by the codec switch itself and re-applied through the per-field reset arrows; between those explicit actions entered values stay authoritative. H.264's 1024-tile is the class the Steam Link client actually negotiates for H.264 (four stacked 1024 tiles = the 4096-row canvas; proven live 2026-10-16: with 1536 stored, the client negotiated 1024x4096 and the mismatch surfaced as a refusal). A tile beyond a codec's negotiated/NVENC limits fails the encoder session openly in the log and the evidence row — it is never silently downgraded. Every applied default updates its editable field, including fields hidden until Advanced Mode is opened. Codec switches do not need to reveal Advanced Mode. A driver capability never silently replaces a user-entered setting; changes surface in the driver log and the UI.

Encoder authority (2026-10-16): tile and bandwidth are passed through without policy clamps. Legacy HEVC-facing feature queries retain their caller codec contract. Separate target-codec checks validate the explicit tile allocation envelope, which prevents startup at an unrelated hardware maximum. Initial allocation and active packed-frame geometry are validated separately; unsupported requests fail rather than changing codec or resolution. Split values are 0, 1, 2, 3, 4 and 15; other values fail explicitly. Values above 0 require an accepted NVENC API 12.1 session upgrade; a refusal shows in the driver log and the Stream Frame evidence row. At every fresh encoder init the AV1 split bits are deferred, and they stay deferred through the connect-time reconfigures until a ~5 s handshake window past the first successful init clears (2026-10-18 zero-ACK guard; the connect-time reconfigure lands before the first keyframe, so first-reconfigure engagement alone still wedged the client live): with split on the first decoded frame the client acknowledges no frames and never recovers mid-session — reconnect required. Since 2026-10-19 the same window is re-armed when a resumed stream is detected (a reconfigure after an encode idle gap of two seconds — a client reconnect that reuses the still-live encode session, which keeps no init), so split cannot ride a reconnect's first frames either; a longer non-reconnect pause (level load, headset idle) also re-arms it, costing one reconfigure without split bits and up to five seconds of single-engine encoding before split re-engages. The deferral is AV1-only: HEVC applies split immediately at init and reconnect, and H.264 does not apply split encoding. Until the post-window engagement the evidence row reports effectiveSplit 0. Multipass and the H.264 GOP, IDR, references, entropy, slices, headers, restriction flag and initial VBV delay now have explicit controls. Their defaults preserve the tested compatibility recipe. Explicit multipass overrides preset merge; automatic keeps the codec/preset recommendation. Manual VUI applies to all three codecs; a metadata range conflicting with active post-pack output fails visibly.

Bitrate fallback retired (2026-10-21): the **Bitrate Fallback** select and its in-memory `driver_vrlink.dll` edits are gone. The proprietary patch paths did not survive Valve updates reliably. The encoder target remains independently controlled by Max Bitrate and the bitrate curve; neither a saved target nor encoder acceptance proves current VRLink allocation, delivered video bitrate or a headset decoder limit. At Constancy 100%, positive requests select the configured maximum target; initialization placeholders are not actual throughput measurements. Saved `streamFrame.nvencVrlinkFallbackMode` values migrate once: `1` becomes Bitrate Constancy 100% in driver load and Companion, then the retired key is pruned. Other saved constancy values remain user-owned. Historical throughput and decoder observations must not be treated as a verified ceiling or bottleneck for a different binary/session.

Bitrate curve (2026-11-07 correction): Galaxy XR scales the adaptive request against `D = min(Max Bitrate, 350 Mbit/s)`. At Linear / Constancy 0%, the target is `min(Max Bitrate, request * Max Bitrate / D)`: Max 500/request 320 gives 457.14 Mbit/s, Max 800/request 175 gives 400, and Max 280/request 200 stays 200. All curve families use the same request domain. The seven Custom points retain their normalized values and interpolation: physical request is `x * D`, base target is `y * Max Bitrate`. P1 owns the zero-request floor; P2-P5 are free; P6 starts the maximum plateau; hidden P7 anchors its endpoint. Point edits affect native NVENC initialization and reconfiguration, not only the preview. Constancy lifts the base curve, then headroom can limit the final average, independently of Force CBR. Neutral builds keep their existing Max Bitrate request domain. The driver retains its five-request median for shaped curves and the instantaneous request for Linear/0%; zero or missing requests retain the existing recovery behavior.

The editable graph uses shared Mbit/s units: Galaxy XR request range 0-350, target range 0-max(350, Max Bitrate). The dashed streamer reference ends at (350,350); the user curve rises above it for Max above 350, or plateaus below it for a lower Max. The thin line and handles show the base curve; the solid line shows the final requested average including constancy and headroom in either rate-control mode. Drawing, hit-testing, numeric entry and dragging use the same physical coordinates. This is a positive-request steady-state map, not a measured output or transport rate. The graph stays locked while SteamVR runs and follows Companion window/tray lifecycle. Schema 6 stamps the request-domain semantics without rewriting saved points, percentages or toggles. Existing five/six-point shapes retain their preceding upgrade; retired `nvencVrlinkClampMbit` remains ignored.

Max Bitrate budget (2026-11-07 correction): Max Bitrate is the applied encoder budget, not a forced constant target. In either rate-control mode the requested average follows the selected curve and constancy, capped at Max Bitrate / (1 + headroom percentage); 0 lets the average use the whole budget. Force CBR selects NVIDIA CBR rate control and its existing low-delay keyframe option; it never selects maximum constancy or bypasses the curve. The tap mirrors the computed average into `maxBitRate` under CBR, where NVIDIA ignores that field; otherwise `maxBitRate` remains the entered budget. Neither mode guarantees constant measured output. Saved tuning and codec defaults are unchanged. The historical 500 Mbit "Packet too big" observation remains a transport risk when the budget is used as a peak; it is no longer a driver clamp. An unrecognized `streamQuality` name falls back to the native defaults (1536 tile, 350 Mbit/s), writes no tier keys, and the Companion shows a toast naming the value and the applied fallback values (including a nonzero Advanced bandwidth override); edit Tile Width or Max Bitrate to replace it.

Encoder budget contracts (2026-10-23): **VBV Encoder Buffer Budget** (formerly Frame Size Cap) requests `target bits/s / nominal FPS * N` bits of rate-control buffering. Zero preserves the caller's buffer size even when bitrate scaling is active. It is not a checked maximum encoded-buffer size or a measured transport limit. **Keyframe Size Budget** is NVIDIA's I/P budget ratio documented for single-frame VBV with CBR. `maxBitRate` is ignored in CBR; setting it equal to the average does not impose a hard output ceiling. AV1 output buffers may include a show picture and preceding no-show pictures, so successful locks per second are not headset display FPS. At 500 Mbps and 90 nominal FPS, one average budget is about 694 kB (0.662 MiB), while VBV 2 requests 11.11 Mbit (1.325 MiB). The confirmed VBV-zero and QP-map lifetime fixes preserve user tuning and do not establish that the recorded oversized-buffer fault is resolved. See the [staged validation plan](NvencBitrateValidationPlan.md); live tests are deferred.

The Stream Quality page shows all six codec recommendations. Changing codec applies that codec's optimized defaults right away (Force CBR is off in every codec row by default since 2026-10-23; switching it on stays a user choice; Multi-Engine Encoding is on in every codec row by default since 2026-10-17 evening — forced, driver-chosen strips, portable across NVENC engine counts, and any allowed value stays a user choice; the Lifted-Blacks Fix is off by default in every codec and turning it on stays the user's own choice) — rows stay freely editable afterwards and the reset arrows reapply the optimized values. Old migrations retain explicitly entered geometry and compatibility values. Fractional/overflowing integer settings report the offending field instead of using an implicit default: the Companion validates each Stream Frame integer row inline against the driver's contract, naming the key and its accepted range while keeping the entered value (the driver still revalidates every request and reports what it refuses). With SDR10 baseline off, an explicit compatibility 10-bit request remains effective and asks the HEVC or AV1 session class for 10-bit; the never-set default is off.

Companion displays the latest accepted codec, dimensions, rate-control mode and split state, plus configuration/picture errors. Evidence must match a freshly verified SteamVR process, module and settings path and expires after five seconds; expiry schedules a real runtime status refresh and, while the verified process still matches, keeps the last observed rejection visible with its age instead of a waiting-only row. This reports encoder acceptance, not received headset frames or measured payload bitrate.

**Start with Windows** (App Settings → Window, 2026-10-26) is independent of Optical Flow and defaults to Off. Enabling it registers the current portable Companion for your Windows account. At sign-in it starts in the tray and restores saved Optical Flow; manual launches open the window. It does not start SteamVR or change Optical Flow, Minimize to tray or close-button preferences. Startup failures reveal the window for recovery. Quit stops Optical Flow for this session but leaves startup registration enabled for the next sign-in.

On first launch before driver installation, an absent `settings.json` is expected and does not raise a tray startup error. Companion preferences use their defaults in memory without creating settings files. Malformed or unreadable files still report errors; restoring saved Optical Flow still requires successfully loaded driver settings.

Windows owns startup registration; there is no duplicate Boolean in `gui-settings.json`. Windows Startup Apps can disable or delay execution even while Companion remains registered. Keep the entire registered portable package, including its `ofxr` directory, at the displayed path. After moving or upgrading to another package, quit any old running Companion, open the desired copy and choose **Use this copy** in App Settings. Opening a different copy never silently redirects startup. Externally changed entries are preserved and reported. Restore defaults leaves Windows registration alone; explicit Uninstall removes matching Companion-owned registration, with conflicts reported for retry.

In **Setup → Restore or remove**, both actions require SteamVR to be confirmed stopped, including its monitor and compositor processes:

- **Restore defaults** resets all driver tuning and app preferences, including appearance, Advanced Mode, and setup verification. Native Identity and NVENC Tap return to their defaults. The reset clears stale telemetry and migration state, restores unchanged journal-owned SteamVR tuning, and makes a recovery backup. The installed driver, registration, saved profiles, and backups stay in place. Start SteamVR afterwards to apply the driver defaults.
- **Uninstall driver** opens a warning with a red confirmation button. It unregisters and removes owned driver packages, clears active driver and app data, and restores recorded SteamVR values or removes app-added keys. Saved distortion profiles and recovery backups are removed with the driver data. The downloaded source package, unrelated drivers, and later external edits are preserved. Verified historical identity leftovers may be removed; original values that were never recorded cannot be reconstructed. A completed uninstall lets the next installation, including the same version, start with fresh defaults.

An incomplete operation shows the remaining work in **Details**; recovery records are kept only while the driver data tree still exists. Resolve the reported issue and retry uninstall; its button remains available even when the driver is no longer detected. Opening Companion after uninstall does not recreate active settings. Direct upgrades continue to preserve saved choices. These operations do not edit NVIDIA Control Panel settings. See [maintenance behavior and validation](CompanionMaintenance-2026-09-26.md).

**Check settings** reads saved configuration and displays each control as **Tab → Container → Setting**, with its value source and a **Show setting** link. Links can reveal advanced controls temporarily without changing Advanced Mode or enabling a prerequisite. Raw file names and keys remain in **Technical details**. The check does not verify the live picture or controller behavior.

Toggle corrections (2026-09-25):

- Grip Touch From Pressure OFF releases any synthesized touch and stops further synthesis. Disable All Controller Features also stops synthesis and skeleton offsets. Re-enabling synthesis works with an already connected controller.
- NVENC Tap OFF stops API upgrades for new encoder sessions. Existing upgraded sessions keep the API compatibility handling they need until closed; reconnect to start a stock session.
- Zero-Copy v3 OFF, Image Enhancements OFF, or inactive eye processing stops texture redirection. Re-enabling waits for active eye processing.
- Steam Link Debug Overlay OFF writes `debugRegionColoring` false, even if it was previously true. `showAdvancedGraphs` is no longer written by the driver: set it in SteamVR Settings > Steam Link > "Show advanced graphs", or with an explicit `showAdvancedGraphs` expert key (honored with Debug Mode off). A value the driver wrote earlier is restored when the journal still proves ownership. Explicit advanced VRLink overrides remain authoritative; uninstall restores unchanged journal-owned values.
- Pose Logging OFF silences pose diagnostics without disabling release latch or release rewind.
- Hitch Diagnostics defaults to OFF (2026-09-26). OFF skips its timing samples, counters, event tags and logs. Enabling it starts a fresh measurement window; explicit saved choices remain supported.
- Legacy encoder imports preserve explicit OFF choices for encoder switches, the headset profile, and CAS. Completed migrations are not repeated; settings already overwritten by an older version cannot be reconstructed automatically.

## GPU capability checks

Hardware gating (2026-11-04) keeps unsupported controls visible with a reason and preserves their saved values. Turning a feature off or choosing a supported alternative remains possible. Unknown support is not treated as unsupported; an editable control is not a promise that the selected GPU will accept it.

The Companion inventories Windows DXGI adapters and reads NVIDIA library information without creating an encoder session. AV1 encoding is unavailable on confirmed pre-Ada NVIDIA architectures. Encoder capacity of zero, missing NVIDIA libraries, failed queries and ambiguous adapter matching remain unknown. The inventory does not guess encoder dimensions, 10-bit support, preset lists or split-frame support from a marketing name.

During encoding, fresh process-bound driver evidence supplies the actual session's codec GUIDs, dimensions, 10-bit capability, engine count and preset GUIDs. Capabilities are cached per encoder handle and retired when that session is destroyed. Unsupported explicit codec, input depth, preset or strip-count requests fail visibly rather than switching codec, reducing the request or rewriting settings. Tap OFF skips these capability probes.

Multiple adapters are not merged into one imaginary GPU. On Intel/AMD plus one NVIDIA systems, the sole NVIDIA adapter that may support NVENC is used as the preferred encoder candidate when the other adapters are confirmed non-candidates. This is not proof of the active GPU or Windows display-primary selection. Multiple NVIDIA candidates or unidentified adapters remain unverified. Fresh encoder-session evidence overrides the candidate; an old session cannot identify the GPU used by a new process.

With NVENC Tap requested, fresh current-process evidence shows an error if the encoder adapter differs from the preferred candidate. The driver also publishes the SteamVR HMD rendering-adapter LUID separately as `graphicsAdapter` in `info.json`, only after a successful nonzero property read. A different renderer produces a separately labeled error even before NVENC opens; different rendering and encoding GPUs alone do not prove streaming will fail. Missing, stale or wrong-process evidence does not establish a mismatch. These notices never switch GPUs, fall back to another codec or rewrite saved settings. Optical Flow continues to use its independent capability check.

NVIDIA Optical Flow is a separate capability from NVENC. Confirmed unsupported NVIDIA modes cannot be armed; FidelityFX and disarming remain available. A failed probe or an ambiguous OpenXR adapter remains unknown, and the running OpenXR layer must still validate its own device. Multipass has no guessed GPU-generation restriction. Hardware fixtures and package builds do not establish headset behavior; that requires a fresh matching SteamVR/OpenXR session.

## Install

1. Unpack the entire release zip. The GUI folder and the `GalaxyXRNative` folder must stay next to each other.
2. Run `Galaxy XR Companion.exe`, open **Setup**, and press **Install Driver**.
3. Optional: use **Setup > Advanced > Driver install location** before installing. The default remains `%LOCALAPPDATA%\GalaxyXR\Drivers`. A custom location must be an absolute folder on a local fixed drive; network, removable, cloud-synced, temporary and reparse-point folders are not supported. The saved choice applies only to the next install or reinstall; it does not move the current installation. The old copy is retained for rollback until uninstall.
4. Older copies of this fork are removed automatically on the first install. If the stock CustomHeadsetOpenVR driver is also enabled, the GUI shows a notice and a "Switch to this driver" button, press it, two drivers must not claim the headset at once.
5. Use **Start SteamVR** on Setup and connect through Steam Link. Wait for driver initialization to be verified, then check the picture and controller tracking in the headset.
4. Use **Start SteamVR** on Setup and connect through Steam Link. Wait for driver initialization to be verified, then check the picture and controller tracking in the headset.

Settings live in `%APPDATA%\GalaxyXR\CustomHeadset\settings.json`, separate from the stock driver's `%APPDATA%\CustomHeadset\` so the two never share state.

## Recommended configuration

Galaxy XR page:

- **Headset**: Native Identity on.
- **Image Settings**: Render Resolution on, 3552×3840 per eye (defaults), Stream Quality: Tile Width 1536, Bandwidth 350 Mbit/s (defaults).
- **Controllers**: Official Controller Layout on. Controller Motion Filter: Kalman CA (default). Leave the offsets alone unless the controllers visibly sit wrong in your hand, the shipped values were measured against the official models.
- **Image Processing**: Enable on.

Device pages: leave **Custom Shader disabled**. The Galaxy XR image processing replaces it for streamed HMDs, the page warns if both are active with color adjustments.

## Frame synthesis

**Async Spacewarp is retired and deleted (2026-11-01).** It could only be implemented by tapping vrlink's private in-process value transport or by running a separate listener beside Steam Link; neither is a supported or stable integration point. The host publisher, automatic half-rate tracker, settings, status rows and ASW-specific tests are removed. Saved `streamFrame.spacewarpEnable`, `spacewarpMode` and `spacewarpSettingsVersion` keys are ignored and pruned from the Companion's next settings save. Optical Flow is the supported PC-side synthesis path. See [Async Spacewarp (retired and deleted)](RetiredHalfRateASW.md).

Optical Flow (OFXR Bridge, 2026-10-17; fork import 2026-10-23): the Companion arms an OpenXR layer that synthesizes intermediate frames on the PC. It bundles djules75's v0.2.14.2 (V557) payload and accepts any downloaded fork through **Install from folder…** without a version-compatibility check. The Companion writes only the settings shared by the verified forks; NVIDIA OFA resolution, Hybrid, 3X, frame-generation mode, Vulkan/D3D11 bridges and other build-specific keys stay in the downloaded build's own tray and are preserved by the merge. See [OFXR Bridge builds](OFXRBridge.md).

After changing anything in the Headset section or the input profile, restart SteamVR.

The [NVENC quality review (2026-09-26)](NvencQuality-2026-09-26.md) explains the retained encoder defaults, online sources, and quality features worth testing next. No universal maximum-quality preset is proven for every GPU and headset stream.

## Controllers

Direct controller timing correction (2026-10-12): in the Galaxy XR build with
Controller Motion Filter **Off**, exact repeated moving poses retain the epoch of the
first received copy. Steam Link 2.0.20 was observed sending approximately 90 Hz
pose payloads at 360 Hz with advancing packet timestamps; re-stamping these
copies resets SteamVR prediction backwards. Only `poseTimeOffset` changes;
positions, rotations, velocities, accelerations and tracking flags are preserved.
All other fields participate in freshness detection, and stationary samples with
zero derivatives pass through. A repeat run is limited to 50 ms; a longer freeze
uses upstream timing until data changes. This preserves the first observed time,
not the unavailable original sensor timestamp. Native hands, HMD, invalid tracking,
other devices, the neutral build and estimator modes bypass this correction.
**Disable All Controller Features** (the former Controller Bypass) disables it. See [validation and limits](ControllerPoseEpoch-2026-10-12.md).

With the official input profile on, SteamVR sees `galaxy_xr_controller`. Games that ship a native Galaxy XR binding use it, everything else falls back to Index controller bindings through the official remapping, so most titles will show Index controllers in their binding UI. Custom per-game bindings made before enabling the profile (when the controllers were Touch) do not carry over.

Controller Motion Filter drives the pose filter. Kalman CA is the default, the tuning row below it shows the gains for whichever mode is selected, and Kalman Advanced Settings holds the rarely-touched knobs. Since 1.0.0 the reported angular velocity is in controller-local frame, which is what SteamVR's own prediction expects.

**Disable All Controller Features** (2026-10-24; the former Controller Bypass) is the master switch at the top of Controllers. On leaves the streamed controllers exactly as Steam Link presents them: no Galaxy XR identity, models or icons, no official input profile or pose components, no grip convention, offsets or pose trims, no grip-touch synthesis, no skeleton offsets, no motion filter (all Kalman modes), no Game Link Layout and no space velocity fix. The per-feature values stay in `settings.json` and return when the switch goes off; the driver applies the off state only to its runtime copy, so a Companion save never rewrites them. Requires a SteamVR restart. It wins over a saved Game Link Layout.

Game Link Layout has its own section under Controllers, next to Controller Fix: the switch and the layout's offsets. It presents the controllers the way Samsung's own PC driver (Game Link / XR Link) does: Steam Link's raw pose with no grip convention shift, Samsung's model at its authored size, Samsung's pose points (grip, aim, tip, base) as authored, and Samsung's input profile with the `samsung_touch` controller type, whose remapping tells Touch-authored games they talk to a Touch. It is an add-on to the selected Controller Motion Filter: the motion stays the mode's. With the mode Off the pose, velocities and accelerations go out as Steam Link delivers them; Samsung's driver zeroes small velocities and all accelerations, this one does not. Steam Link's own velocities sent that way made Half-Life: Alyx throws fly sideways, Kalman CA threw straight. Turning it on or off needs a SteamVR restart.

While it is on, the Grip Convention, the Controller Offsets and per-hand trims, the model scale, the mesh offset, the hand anchor and the aim trim are not applied; they come back when it goes off. The layout has its own offsets instead, in the same section (`controllers.gameLinkLayout` in settings.json): authored for the left controller and mirrored for the right, rotation 2 / -5 / -9 deg and position 0.5 / -1.5 / 0.5 cm by default. Disable All Controller Features wins over the layout: no layout is applied while it is on.

Settings files from the builds where the layout was a mode are read as before: `kalmanCAGameLink` and `native` are Kalman CA with the switch on, `nativeGameLink` is Off with the switch on. `velocityOnly`, the removed Kalman CA (Velocity only) mode, is read as Kalman CA.

Controller pose publication (2026-09-25): corrected pose, velocity and offsets reach SteamVR while a physical Galaxy XR controller is connected and reports valid `Running_OK` tracking. Native hands, unrecognized devices, and invalid/disconnected controller samples retain the original Steam Link pose and tracking flags. The estimator still processes loss/reacquisition internally, but loss-coast output and `forceTracking` status promotion are not published on those samples. This preserves the preceding hand-compatibility patch's loss behavior while restoring corrections during valid tracking; it does not restore synthetic tracking through a dropout.

The earlier hand-compatibility patch calculated Kalman corrections but discarded them, so a `CA FULL active` log alone did not prove the game received them. After installing a build with restored publication, check throwing with both controllers, switch physical controllers to native hands and back, and reconnect the stream. Verify role assignment and bindings as well as throws. The previous patch recorded hand-role failures even with controller-only corrected poses; preserving source loss flags narrows that risk but requires this live check.

Controller Offsets (under Controllers Advanced) are authored for the left hand and mirrored to the right by default. Per-hand trims appear when Mirror is off and are added on top of the shared offsets.

## Image processing notes

- **Saturation / Contrast / Gamma**: same semantics as the original shader (50 and 2.2 are neutral).
- **Vibrance**: smart saturation, changes muted colors most and vivid colors least. Stacks with Saturation.
- **FXAA**: anti-aliasing before the encode.
- **Sharpening (CAS)**: with Image Enhancements enabled, Post-pack sharpens the packed frame on NVIDIA with the NVENC Tap on, even when color and distortion controls are neutral. Its fovea/periphery strengths and Off selection apply live; turning Image Enhancements off also stops it. Pre-encode provides per-eye strength for AMD or when the tap is off. Use one sharpening mode at a time.
- **Dither**: helps banding in dark gradients. The encoder eats some of it, but low amplitude noise before quantization still helps.
- **Dim Screen When Idle**: dims the image when the headset is not moving for a while.
- **Color Matrix**: advanced gamut/white point correction. Empty = off.

## SDR 10-bit baseline

A switch on Image Settings (Image Processing), on by default (owner directive 2026-10-23); an explicitly saved Off is preserved. It asks the stream for 10-bit HEVC or AV1; H.264 cannot carry 10-bit, so selecting that codec turns it off and its switch stays disabled until another codec is selected. The driver also suppresses the baseline request whenever H.264 is the saved codec, even if a hand-edited file still stores the baseline On, and logs the suppression; an explicit advanced `profileSupports10bit` request remains user-owned. It is a request, not a guarantee: the device decides what it actually negotiates.

When enabled, the driver:

- **Requests the profile (restart or reconnect).** At SteamVR start and when the headset attaches it writes the vrlink profile for the connected model with `supports10bit` on, through the model-aware writer and settings journal. The retired `force10bit` stays off. A running stream is not renegotiated, so restart SteamVR or reconnect the headset.
- **Leaves the picture alone (2026-10-17).** Image Enhancements and the baseline are independent: the baseline does not reset adjustments, turn the master off, clear consent, or touch stream tuning. Picture controls apply whenever Image Enhancements is on, with the baseline on or off.
- **Respects the Image Enhancements master.** Master off keeps everything neutral (no host pass, post-pack or VUI overrides). Master on applies stored settings as-is, including post-pack sharpening and VUI metadata; a metadata range conflicting with post-pack output still fails visibly.

Image Enhancements itself defaults On since 2026-10-17, so fresh installs apply their picture settings with or without the baseline. Stream quality, bitrate, encoder presets, tracking and controller tuning stay preserved.

**Consent is retired (2026-10-17).** The owner verified the combination on hardware: no quality warning is shown in either direction, editing picture controls needs no consent, and `galaxyXr.sdr10AllowEnhancements` is no longer read or written (kept in files for compatibility).

**APK side is a separate manual step; the host does not send it.** Apply the Steam Link patch options yourself: `profile=neutral`, `outputPrecision=srgb8-highp`, `dithering=off`, `use8BitOutputWhenDithering=false`. Note `neutral` keeps Valve's `_valve1_d2020d709` matrix, it is not an identity transform end to end.

**Status.** Image Settings shows the baseline status with the 10-bit SDR switch and exposes the picture controls. A device custom shader enabled for this headset still conflicts with the baseline request and shows a warning.

**Rollback.** Turning the baseline off disables its 10-bit capability request (`supports10bit=false`); Image Enhancements and your picture settings are untouched. The explicit false is journaled even when Galaxy XR Headset Profile is off, so removing the key cannot accidentally restore an earlier true. Schema 2 retires the old enabled `profileSupports10bit` default only when the baseline is off; custom picture/encoder tuning and explicit advanced overrides are preserved. Uninstall/recovery restores original values only while the current values still match the journal. Requires a SteamVR restart and reconnect. A capability request does not guarantee a live 8-bit codec; verify the connection log.

**Limits.** Requested is not observed: after a SteamVR start, check `driver_vrlink.txt` for `Using 10bit mode: 1`. Physical panel precision is unverified, and the authorized runtime test matrix has not been run.

Full design, exact override list, proof levels and the runtime matrix: [VD-LIKE-SDR10-IMPLEMENTATION-PLAN.md](../../steamlink-patches/diagnostics/steamlink-colour/VD-LIKE-SDR10-IMPLEMENTATION-PLAN.md) (§4.2, Phase 2, Phase 5, Phase 6).

## Distortion correction (static)

Symptom: fixate a point, rotate your head, the world ripples or swims. Most likely cause: the headset's built-in lens correction is slightly off; the error is a function of distance from the optical center. The correction applies a small counter-warp to the streamed image.

There are two ways to get a correction. The camera measured displacement map is the primary path; the radial curves are kept as a by-eye and smooth-prior path.

### Camera measured (displacement map)

A per-eye displacement map measured with a calibrated camera in front of the lens, either an automatic Gray-code sweep or manual editing against a ground truth grid. See [TunerUsage.md](TunerUsage.md) for the full workflow, `streamFrame.calib.*` for blackout / capture mode / patterns, and `streamFrame.brightness` for the always-on brightness multiplier.

### By eye (radial curves)

The curve sets a radial scale per ring around the optical center: 1.0 leaves that ring untouched, above 1.0 pulls its content toward the center, below pushes it outward. Real corrections are within about a percent of 1.0.

Suggested calibration workflow (WIP):

1. Stand in front of straight lines or text (the SteamVR construct grid works, or testHMD works).
2. Start in k1/k2 mode. Fixate a grid/text, rotate your head, nudge k1 in ±0.005 steps, refine periphery with k2.
3. Press "Convert k1/k2 to spline" to keep the shape and gain per-radius control points. Drag points, double click adds, right click removes.
4. Use the Annulus Tuning Band to isolate one radius band while tuning its control point (diagnostic only, disable for normal use).
5. If the residual differs between eyes or directions, enable Per Eye and/or Per Axis curves. The existing curve is copied as a starting point; tabs above the plot select which curve you are editing, siblings draw dimmed.
6. Optical Center Offsets move where the rings are anchored, per eye, if the residual is asymmetric around the center.
7. Eye Alignment (inside Distortion Correction) shifts each eye's image for prism-type misalignment. It is not a distortion fix; use it only if lines converge differently in each eye.

Calibrated one eye only? `python tools/gxr_mirror.py` mirrors it to the other. Lens distortion should be symmetric by design and a shared mirrored profile avoids inter-eye disparity, which is worse for the visual system than a shared error.

Share Distortion Profile exports and imports profiles as text or JSON so they can be posted and compared.

## Advanced: blackout

Panel Blackout (Testing) (Advanced section) turns both panels black while tracking, streaming and the game keep running. Use it when the headset stays connected but nobody is looking through it, while developing or testing, to avoid burn in. It needs Enable Image Processing on, and the calibration banner reminds you while it is active.

## Troubleshooting

Check `Steam\logs\vrserver.txt`:

- `FrameComponentShim: wrapping IVRDriverDirectModeComponent`: the frame path is hooked. Missing: the headset driver is not direct mode, or the driver did not load (check for duplicate registrations).
- Manual render resolution uses the per-eye width and height entered in Image Settings > Render Resolution (3552x3840 by default), without forcing a refresh rate. The VRLink display callback preserves these values above 4096 per axis, so 5376x4973 no longer becomes a square. These are the base dimensions at SteamVR Custom 100%; Auto/global/per-game scaling still applies. Reset arrows restore native defaults, and turning the override off retains the manual values. Your selected rate (for example, 75 Hz) is preserved. Earlier refresh-rate overrides are restored only with journal ownership and an unchanged value. Resolution changes take effect on the next SteamVR start.
- `GalaxyXR: stream quality '<preset>'`: the preset was applied. Takes effect at the next headset connect.
- `GalaxyXR: SDR10 baseline: profile + supports10bit forced on ... REQUESTED ONLY`: the SDR 10-bit baseline forced the profile request; the device confirms at connect. Check `driver_vrlink.txt` for `Using 10bit mode: 1` after the next SteamVR start.
- `FrameProcessor: matched hmd adapter <gpu>`: processing runs on the GPU SteamVR renders on. `no adapter matched` / `failed to create D3D11 device`: report with your GPU setup.
- `FrameProcessor: OpenSharedResource failed`: shared texture access problem, usually wrong adapter (see above).
- `FrameProcessor: AcquireSync returned 0x00000102` occasionally is normal (busy frame skipped); constant spam is a problem you should report.
- `FrameProcessor: baked distortion lut (...)` appears whenever curve settings change.
- `FrameProcessor: PS compile error: ...`: a live edit of `resources\shaders\d3d11\vrlink_layer_ps.hlsl` has a typo; the previous working shader stays active.
- `Config: schema migration ...` on first start after upgrading: expected once. It resets Direction Lead and the shared controller offsets to the new defaults.

"Changes nothing": make sure Enable Image Processing is on and you are testing with something non-neutral (saturation 0 is unmissable).

"Controllers show as Index": that is the official profile's fallback and expected. See Controllers above.

"Headset still shows as vrlink / generic": Native Identity needs a full SteamVR restart, not a compositor restart.

If you have any issues, open an issue on the GitHub page linked in the GUI's About page and attach your `Steam\logs\vrserver.txt`. Please don't open them on the original sboys3 repository.

Codec startup diagnostics (2026-10-17): the first startup/initialization failure is retained separately from later reconfiguration or encode failures. The Companion shows that original reason and the latest failure for the verified driver process. H.264 tiles above 1024 show a warning and remain editable; reset applies the 1024 recommendation. Force Constant Bitrate defaults Off; ON requests CBR, OFF leaves the caller rate-control choice, whose latest accepted mode is displayed beside the switch.
