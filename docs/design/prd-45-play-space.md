# Floor and play space (task 45)

## Need

SteamVR places the dashboard, Steam's windows and the environment relative to the floor and the standing universe. The user saw the windows below eye level, and the hold-to-recenter (which works: SteamVR's indicator fills and the compositor logs "Recenter action triggered. Resetting zero pose") moved nothing. A Steam Frame keeps a floor and a play space per room, restores them when it recognises the room, and offers SteamVR's playspace menu (recenter, floor height, boundary).

## Findings (2026-12-14)

- **SteamVR has no play space:** there is no `chaperone_info.vrchap` in the home, so there is no standing universe, no floor and no stored forward direction; a recenter has nothing to reset.
- **Head height:** driver_q3s reports Meta's head pose as it is. Meta's origin is the head pose where tracking started (a "local" space, not floor-based): with the headset worn the head was at y = 0.27 m. SteamVR, with no play space, takes that as a floor-based height.
- **Meta's floor on Horizon** comes from Guardian (`com.oculus.guardian`, Meta's Java framework), which pushes it into the tracking services (for example `IInsideOutBodyTrackingService.setFloorHeight` and `setUserHeight`). Meta's tracking engine also estimates the floor itself (`libtrackingengines.so`: `planepipeline::FloorPlaneEstimator`, `FloorPlanePipeline`, `FloorPlaneFilter`; `libmrengine.so`: scene floor planes, "Floor plane height"), but no service or broker region in the base exposes a floor: the broker's regions are the trackers (head, hands, controllers, body, face, eyes, anchors, depth), `ITrackingEnvironment` has only `getSharedMemory` and orientation-only mode, and `dumpsys TrackingEnvironment` and `dumpsys tracking` show anchors and submaps, no floor.
- **Meta's map is transient here:** `dumpsys tracking` shows "Vega Map Context ... (Transient)", and the tracker logs "MapDB: Attempt to load with empty list" on every start. The engine has full persistence (`AnchorPersistence::discoverSpaces/saveSpaces/eraseSpaces`, "promoting active map context (transient -> persistent)", submap list providers that pick candidate maps by Wi-Fi scans: `wifiSubmapListProvider`, the journal's `WIFI_DISTANCE_MODEL`), but the promotion and the list of spaces come from a client (on Horizon, Guardian's setup and Meta's spaces service), and the base's `/data` is RAM apart from `/data/vendor/wifi`. So Meta's origin moves at every boot (wherever the headset is when tracking starts: on the desk or on the head).
- **The Steam Frame** (driver_cv) keeps one SteamVR chaperone universe per relocalized map of its own SLAM service ("persistent_map_from_map", "CurUniverseIsRelocalized", states for half and full chaperone, "save standing"), and restores the floor and bounds when the map is recognised.
- **The reference ports** wrote a default universe into `chaperone_info.vrchap` before vrserver starts and set the HMD properties 11003 (`Prop_SupportsInHMDRoomSetup_Bool`) and 11004 (`Prop_VRLinkClientHMDSupportsRoomSetupRequests_Bool`) for SteamVR's playspace menu (recenter, adjust floor height, set up playspace); a driver-provided chaperone JSON broke saving.

## The tracker's own floor estimate (2026-12-14, later)

- Guardian (`/system_ext/priv-app/Guardian`, native `libguardian.so`) runs on Meta's OpenXR runtime with internal extensions (`xrCreateGuardianFreespaceFeatureMETAI`, `xrSaveSpaceFB`, `xrDiscoverSpacesMETA`, `xrGetSpaceRoomLayoutFB`, ...), so it cannot run without Meta's VR runtime. It reads a floor from the tracker: `slamFloorHeight`, `isSlamFloorHeightValid`, "Max Auto Floor Height (SLAM)" (Horizon's automatic floor). Map persistence on Horizon goes through the same runtime (`xrSaveSpaceFB`, `SpatialPersistenceService`).
- `ITrackingEnvironment.getSharedMemory` (transaction 1; 2 and 3 are the orientation-only mode) returns a 32-byte region, double-buffered in pairs: a sequence number, a state (2), a counter (15635) and a float pair that reads NaN with the headset lying on the desk. `libtrackingengines.so` is the only producer of `slamFloorHeight`, so the NaN pair is most likely the tracker's floor estimate, not yet valid (`q3s-trackbridge --probe-env`).
- If it is: the bridge hands the floor to driver_q3s, which reports poses floor-based (or gives SteamVR the standing transform), so every session gets the floor automatically, as Horizon's auto floor, independent of map persistence. To confirm: read the region while the user wears the headset and walks a few steps.

## Why a quick fix is wrong

A floor or play space stored in SteamVR's file is valid only while the tracking origin stays where it was: after the next boot Meta's origin is elsewhere (and the head height at start differs between sitting, standing and the desk), so a stored floor would be wrong, possibly by a metre. A default eye height (Meta's SDK uses 1.675 m when no floor is known) fails in the common case here, a boot with the headset on the desk.

## Design v1 (rejected 2026-12-15)

The first design kept Meta's room data as Horizon's Guardian does and used SteamVR's floor adjustment as a fallback. The user rejected it: SteamOS VR must be complete and proper on its own, with Horizon OS only as a debugging reference, not a source of room data or fallbacks.

## Design v2 (2026-12-15)

The split is the Frame's: SteamVR owns the room, the tracker only tracks. On the Frame, driver_cv keeps SteamVR's chaperone universes (states: no chaperone, half, full, and their relocalized forms), tells Valve's XRService to build a relocalization map for each universe, and switches to a universe when XRService reports that it recognised the room (driver_cv strings: "tell xrservice to start building the reloc mapping for a full chaperone universe", "Handle the xrservice relocalization ... the relocalized chaperone universe id", `/chaperone/persistent_map_from_map/transform`). On the 3S, Meta's tracker takes XRService's place:

1. **The tracker's own map store, kept by SteamOS.** Meta's tracking engine has map persistence and relocalization in itself (the Vega mapper: `VegaMapDb`, `updateMapPersistency`, "Relocalization + ViT succeeded on submap", anchor persistence). Its store lives with the tracker in the Android base, kept in /var/lib/q3s as XRService keeps its maps on the Frame. Nothing of Guardian, Meta's OpenXR runtime or Horizon's room data is used.
2. **Universes in driver_q3s, as driver_cv:** one SteamVR universe per persistent tracker map. When the tracker relocalizes into a known map, the driver switches SteamVR to that map's universe and SteamVR restores its own bounds, floor and forward direction from `chaperone_info.vrchap`. A new room starts with no chaperone until the user sets one up.
3. **The floor from the tracker's estimate:** the environment region's float pair (NaN when not worn, about -0.76 m worn, confirmed 2026-12-14) gives the standing universe's floor in every session, before any room setup, as XRService gives the Frame's.
4. **SteamVR's room setup and playspace menu as on the Frame:** the HMD properties for in-headset room setup (11003, 11004), the chaperone setup events (start, cancel, floor height adjustment) handled as driver_cv handles them, recenter through SteamVR.

Open points, to research before the implementation:

- **R1:** which of the tracker's own service calls promote the transient map to a persistent one, list the stored maps and report relocalization, without Meta's OpenXR runtime (on Horizon these go through `xrSaveSpaceFB`, `xrDiscoverSpacesMETA` into the tracker); and where the map store is (the engine's "MapDB: Attempt to load with empty list" at every start; Tabby key-value tasks in `libtrackingengines.so`).
- **R1 findings (2026-12-15):** no binder interface of trackingservice carries map persistence. Meta's OS SDK (`libossdk.oculus.so`) still has `createMapManager` on the broker's region type 1 (4008 bytes), but its calls answer "MapManager::list / load / keep / getCurrent / removeAll / stopMapExpansion no longer supported via OSSDK": persistence moved to `SpatialPersistenceService` (a Java service in system_ext with an 11 MB JNI library and `libspatial_persistence_server_plugin.so`, a plugin of Meta's runtime, plus cloud anchor upload and share libraries). That needs Android's Java runtime and Meta's VR runtime, so it cannot run in our base, and using it would be a Horizon dependency. The broker regions the OS SDK uses: 1 map manager (4008 bytes), 2 body (3888), 3 controllers with input, haptics and the input hub (14208), 4 eye (2504), 5 face (1336), 6 hands (7008), 7 head, 8 orthofit (248). Choices left for persistence: (a) our own persistence that drives the tracker's map store directly (the type 1 region and the plugin's calls into the tracker, to reverse); (b) a universe per session with the tracker's floor, no room memory across boots. (b) is complete SteamVR behaviour for one session and needs no reverse engineering; (a) adds what the Frame has across boots.
- **R2:** how driver_cv talks to SteamVR's chaperone (`IVRChaperoneServerDriver_XXX`, internal) versus the file and properties that SteamVR's public driver interface allows; the reference ports' driver-written chaperone JSON broke saving.
- **R3:** the floor pair's frame (relative to the tracker's origin) and its behaviour across relocalization.

## Verification (when implemented)

- Head height above the floor plausible with the headset on the desk (desk height) and worn (the user's eye height).
- After a reboot in the same room: the tracker relocalizes (journal), the same universe is restored, the floor and bounds are where they were.
- Hold-to-recenter visibly turns the scene to face the user.
