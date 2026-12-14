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

## Why a quick fix is wrong

A floor or play space stored in SteamVR's file is valid only while the tracking origin stays where it was: after the next boot Meta's origin is elsewhere (and the head height at start differs between sitting, standing and the desk), so a stored floor would be wrong, possibly by a metre. A default eye height (Meta's SDK uses 1.675 m when no floor is known) fails in the common case here, a boot with the headset on the desk.

## Design (proposed; needs the user's choices)

1. **Stable tracking space, as Horizon:** keep Meta's maps across boots (a persistent folder in the home for the tracker's map store, found from the tracker's own paths) and act as the client that Guardian is on Horizon: promote the map to persistent when a play space is set up, and give the tracker the list of known spaces so it relocalizes. Research first: the calls Guardian makes (the Java framework's tracking service interface in `com.oculus.os.platform.jar` and the Guardian APK, read only), and where MapDB stores maps.
2. **SteamVR universes, as the Frame:** one chaperone universe per Meta space (`Prop_CurrentUniverseId_Uint64` from the space's UUID), so SteamVR restores the floor and bounds when the room is recognised; a new room gets a new universe.
3. **Floor:** take Meta's floor when the tracker provides one (the engine's floor plane, if a client can ask for it), else SteamVR's own "adjust floor height" step of the playspace menu (usable with the head-gaze click), stored with the universe.
4. **Playspace menu:** the HMD properties 11003 and 11004, so recenter, floor height and boundary setup are in SteamVR's dashboard as on the Frame.

Interim (until 1 works): only the playspace menu, with the floor set per session; it is honest about the moving origin, but the floor would need setting at each boot. To be decided with the user.

## Verification (when implemented)

- Head height above the floor plausible with the headset on the desk (desk height) and worn (the user's eye height).
- After a reboot in the same room: the tracker relocalizes (journal), the same universe is restored, the floor and bounds are where they were.
- Hold-to-recenter visibly turns the scene to face the user.
