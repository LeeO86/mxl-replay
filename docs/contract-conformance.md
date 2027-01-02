# Conformance

How mxl-replay meets the contract for MXL media functions. Status: met, gap, or not applicable. "Tested with the image" and "by hand" mean: not in CI. A SHOULD that is not met is a gap too, or is named in the text.

134 met, 21 gaps, 34 not applicable.

| Id | Status | Evidence |
| --- | --- | --- |
| CON-1 | met | This table. The gaps below are open. |
| CON-2 | met | This table. |
| CON-3 | met | This table: a deviation from a SHOULD is a gap with "SHOULD" in the text, or is named in the evidence. |
| CON-4 | met | This file. |
| CFG-1 | met | `src/config/config.cpp`; one optional JSON file. |
| CFG-2 | met | `tests/unit/test_replay.cpp` "config env overrides the file and unknown env keys are ignored". |
| CFG-3 | met | The same test. |
| CFG-4 | met | Exit 78 with the name of the setting. Tested with the image (`REPLAY_FORMAT`, `NMOS_HOST_ADDRESS`, `WEB_PORT`, `WIDGET_FRAME_ANCESTORS`). |
| CFG-5 | met | README "Configuration" (name, default, meaning). All need a restart except what README "Operation" says can be changed in the UI. |
| CFG-6 | met | `MXL_HISTORY_DURATION_NS` and `STATE_DIR` are read as second names of `MXL_HISTORY_DURATION` and `REPLAY_STATE_DIR` (`tests/unit/test_config_file.cpp`). |
| CFG-7 | met | There are no secrets; the export says `"secrets":false`. |
| CFG-8 | met | Nothing is fetched at start; no proxy setting is used. |
| CFG-9 | met | `tests/unit/test_config_file.cpp` "the state file keeps only the UI's keys: platform keys leave it, env wins". |
| MXL-1 | met | `src/domain/scan.cpp`, scanned at every try; two domains with one id: the one with the flow, then the one where it is alive (`tests/integration/inputs.py`). |
| MXL-2 | met | `ensureOutputDomain()`, `tests/unit/test_replay.cpp` "output domain is created once". |
| MXL-3 | met | Exit 78 with both ids, the file stays (`tests/unit/test_replay.cpp`, the same test). |
| MXL-4 | met | Only the own output domain is written; one with another id is refused. |
| MXL-5 | met | `tests/unit/test_replay.cpp` "output domain is created once and only removed when the id matches". |
| MXL-6 | met | No `hostIPC` in `deploy/`; tested in a container with its own IPC namespace. |
| MXL-7 | met | Reads `video/v210`, `audio/float32`; writes these and `video/smpte291`. |
| MXL-8 | met | The format is part of the video and data flow ids; README "What an instance writes and needs". |
| MXL-9 | gap | `MXL_HISTORY_DURATION` works. SHOULD: the default is 2 s, not 200 ms. |
| MXL-10 | met | README "What an instance writes and needs". |
| MXL-11 | met | One commit per frame, the hint is the same number (960 at 50p; 1601 at 29.97, where commits are 1601 and 1602). `src/mxl/io.cpp`. |
| MXL-12 | met | `tests/integration/inputs.py`: the source is stopped, removed, replaced or moved in 19 ways; new picture and new sound within 3 s. A live channel keeps the last picture while the camera is away (silent; the same test checks both); the status and `recording_stopped` say that nothing is recorded. Copied flow files that nobody writes are opened again every 2 s. |
| MXL-13 | met | `record_dropped_total`, `record_invalid_total`, `record_audio_missing_total` per camera, `input_missing_samples_total` per input. |
| MXL-14 | gap | SHOULD: there is no setting for a read delay. The readers are two frames behind, at most what the history of the source allows (`tests/integration/inputs.py`). `REPLAY_LIVE_DELAY_FRAMES` delays the live output. |
| MXL-15 | met | Commit in `docker/Dockerfile` and `.github/workflows/ci.yaml`. |
| MXL-16 | not applicable | A rule for the whole installation; the commit is in the label `io.dmf.mxl.revision` and in `mxl_replay_info`. |
| MXL-17 | met | A change of the commit gets an entry of its own in `CHANGELOG.md`; there is none in 1.12.0. |
| MXL-18 | met | The replay never calls the MXL garbage collection; removal only with the own id and never with other domains inside (`tests/unit/test_replay.cpp`). |
| TIM-1 | met | `src/mxl/io.cpp`; `tests/unit/test_replay.cpp` "tai index matches the MXL rounding vectors". |
| TIM-2 | met | Playout is paced by TAI (specification §5.1). |
| TIM-3 | met | Log `timing_untrusted`, `timing_trusted` in `/readyz` and as metric; the start goes on. The wrong clock itself was not tested. |
| TIM-4 | met | Picture, sound and data of a channel are made for the same grain by one thread; `tests/unit/test_transitions.cpp` for transitions. |
| TIM-5 | gap | Documented (README, `REPLAY_LIVE_DELAY_FRAMES`). SHOULD: there is no metric for the delay. |
| NMOS-1 | met | nmos-cpp; `tests/nmos/amwa.sh` is run by hand and was not run for this table. |
| NMOS-2 | met | `src/nmos/node.cpp`. |
| NMOS-3 | met | `tests/unit/test_replay.cpp` "nmos ids are deterministic uuid v5"; the same ids after a restart in `tests/integration/nmos_state.py`. |
| NMOS-4 | met | The id depends on the camera or channel number. |
| NMOS-5 | met | `tests/unit/test_replay.cpp` "nmos ids are deterministic uuid v5". |
| NMOS-6 | met | `NMOS_LABEL`. |
| NMOS-7 | met | On node and device, `tests/integration/nmos_state.py`. |
| NMOS-8 | met | `<channel>:Video`, `Audio` (or the label of each audio track), `Data`, `<camera>:Video Phase k` (specification §9). |
| NMOS-9 | met | README "What an instance writes and needs". |
| NMOS-10 | gap | SHOULD: labels come from `CAM<n>_LABEL` and `CH<n>_LABEL`; the same label given twice is not refused, only logged (`same_label`) and shown in the UI, and the group hint is then the same too. |
| NMOS-11 | gap | A label changed by a config import reaches NMOS at the next start only. |
| NMOS-12 | met | `REPLAY_INPUTS`, `REPLAY_CHANNELS`, `REPLAY_FORMAT`. |
| NMOS-13 | met | README "Configuration". |
| NMOS-14 | met | Default `false`: no browse, no mDNS, no Avahi or D-Bus. |
| NMOS-15 | met | Registry killed and back empty: the node returns, `tests/integration/nmos_state.py`. |
| NMOS-16 | met | `src/config/config.cpp`, `src/nmos/node.cpp`. |
| NMOS-17 | met | A loopback address in `NMOS_HOST_ADDRESS` exits 78 (tested with the image). |
| NMOS-18 | met | `PREVIEW_WHEP_URL`, `PREVIEW_HLS_URL`. |
| NMOS-19 | met | `tests/integration/nmos_state.py`. The format only changes with a restart. |
| NMOS-20 | met | `tests/integration/nmos_state.py`, `tests/integration/inputs.py`. |
| NMOS-21 | met | `tests/integration/inputs.py` "off_on": the recording stops, and starts again with the same parameters. |
| NMOS-22 | met | `tests/integration/nmos_state.py`, `tests/integration/sender_enable.py`. |
| NMOS-23 | met | State `waiting`, then `running` when the flow appears (`tests/integration/inputs.py`). |
| NMOS-24 | met | `routes.json`; `tests/integration/nmos_state.py`. |
| NMOS-25 | met | It only reads the Query API. |
| NMOS-26 | met | `tests/integration/sender_enable.py`: the flow is no longer written and goes from the disk, `true` writes it again within 1 s; also after a restart and with readers attached. |
| NMOS-27 | gap | SHOULD: the Connection API starts after the buffer is indexed. |
| NET-1 | met | README "Configuration", also the MediaMTX and TSL ports; the NMOS WebSocket port is `NMOS_PORT` + 1. |
| NET-2 | met | Two instances with different ports in one network namespace, tested with the image. |
| NET-3 | met | Exit 75 for the web port (`tests/unit/test_replay.cpp`) and the NMOS port (`tests/integration/nmos_state.py`). |
| NET-4 | met | `deploy/k8s/deployment.yaml` uses the pod network. |
| NET-5 | met | `TSL_ENABLE` is `false` by default. |
| NET-6 | met | The built-in MediaMTX takes RTSP on 127.0.0.1 only (`tests/unit/test_preview.cpp`). |
| NET-7 | gap | In WebRTC mode without `PREVIEW_WHEP_URL` / `PREVIEW_HLS_URL` the page uses the plain HTTP ports of the built-in MediaMTX. SHOULD: the UI uses absolute paths and does not work under a sub-path. A proxy must pass `Host` or `X-Forwarded-Host` (README "Operation"). |
| NET-8 | gap | SHOULD: an upload is one request. |
| HLT-1 | met | `tests/unit/test_replay.cpp` "engine answers livez while the buffer is indexed" and "livez: a media thread that makes no pass for 10 s". |
| HLT-2 | met | `tests/integration/nmos_state.py`, `tests/unit/test_replay.cpp` "readyz waits for the first registration, a registry lost later keeps it". "Registered" means that the Query API has listed the node; after an unclean end this can still be the old record. |
| HLT-3 | met | Inputs are not part of it. |
| HLT-4 | gap | Web port: under 100 ms with stalled clients (`tests/integration/slow_client.sh`), and answered at the connection limit (`tests/unit/test_limits.cpp`). The NMOS port (nmos-cpp) has no limit on idle connections and shares the file handles of the process. Not measured under full GPU load. |
| HLT-5 | met | `tests/unit/test_replay.cpp` "engine answers livez while the buffer is indexed". |
| HLT-6 | met | README "Exit codes"; 75, 78 and 143 tested with the image. |
| SHD-1 | met | 143 after 3.5 s, tested with the image; the domain is removed; the node is deleted (`tests/integration/replay.sh`). |
| SHD-2 | met | `tests/unit/test_replay.cpp` "output domain is created once and only removed when the id matches"; not while another instance writes in it, `tests/integration/nmos_state.py`; only MXL's files, `tests/unit/test_limits.cpp`. |
| SHD-3 | met | Work still running after `SHUTDOWN_TIMEOUT_S` is abandoned; MediaMTX is stopped. |
| SHD-4 | met | 7.9 s with a dead registry, tested with the image. |
| SHD-5 | met | SIGKILL and start with the domain left behind: ready again after 0.3 s, clips kept (by hand, small buffer). |
| SHD-6 | met | Stop and start with the same seed, `tests/integration/nmos_state.py`. |
| STA-1 | met | `REPLAY_STATE_DIR`, default `/config`. |
| STA-2 | gap | The recordings are in `REPLAY_STORAGE_DIR`. `mediamtx.yml`, a generated file, is in the state directory. |
| STA-3 | met | README "What an instance writes and needs". |
| STA-4 | met | Read before the first grain. |
| STA-5 | met | `routes.json` and `config.json`: write, sync, rename. `index.sqlite` (WAL): an online backup while the replay ran was complete (by hand). |
| STA-6 | gap | SHOULD: `routes.json` holds domain ids and flow ids only; the export has the settings with paths and addresses, over which the environment wins. |
| STA-7 | gap | Older catalogs are read (`tests/unit/test_replay.cpp` "a catalog from before playlist loops gets the column"). SHOULD: the catalog has no version, so there is no message for a newer one. |
| STA-8 | met | `REPLAY_STORAGE_DIR`; clips refer to camera and time. |
| STA-9 | gap | The start goes on, but clips whose recording is missing are not reported. |
| STA-10 | met | `<REPLAY_STORAGE_DIR>/incoming` and `/.mxl-replay-downloads`; the start removes only the replay's own leftovers (`tests/unit/test_limits.cpp`). |
| STA-11 | met | Full state volume (by hand): recording goes on, `routes.json` and the catalog stay good, the log says `catalog_write_failed` or `state_write_failed`. A clip or playlist change that cannot be saved is answered with 507 and changes nothing (`tests/unit/test_replay.cpp` "a change that cannot be saved is answered with 507 and leaves everything as it was"). Full buffer disk: `storage_write_failing`. |
| STA-12 | met | Only an idle playlist plays at start, when it is set. |
| STA-13 | not applicable | There are no secrets. |
| EXP-1 | gap | Settings, clips and playlists. The active connections (`routes.json`), the audio items and the saved setups are not in it. |
| EXP-2 | met | `tests/unit/test_replay.cpp` "config export is json and import restores a clip". |
| EXP-3 | gap | Clips whose recording is missing are not reported. |
| EXP-4 | not applicable | There are no secrets. |
| EXP-5 | met | Clips refer to camera and time. |
| API-1 | met | README "Operation". RECOMMENDED: there is no OpenAPI document. |
| API-2 | met | `/api/v1/events`; `tests/integration/slow_client.sh`. |
| API-3 | met | The state comes from the server; the keyboard map and the shotbox filter are kept in the browser. |
| API-4 | not applicable | There is no token. |
| API-5 | met | `mxl_replay_info`. |
| OBS-1 | met | `tests/unit/test_replay.cpp` "metrics render the replay prefix". |
| OBS-2 | met | `mxl_replay_`. |
| OBS-3 | met | New names are only added. |
| OBS-4 | met | Camera, channel, state and reason, all fixed. |
| OBS-5 | met | `mxl_replay_info{version,mxl_revision,backend}`. |
| OBS-6 | met | `mxl_replay_timing_trusted`. |
| OBS-7 | not applicable | No real-time scheduling. |
| OBS-8 | met | Per camera: dropped, invalid, audio missing, unsupported by reason, write errors. Per channel: late grains, resyncs, interpolation fallbacks. |
| OBS-9 | met | Read from counters on the web thread. |
| OBS-10 | met | JSON lines with a level. SHOULD: there is no general rate limit; the known repeating errors have their own. |
| OBS-11 | met | `tests/unit/test_replay.cpp` "metrics have one TYPE line per name". |
| PRV-1 | gap | Published only with `REPLAY_PREVIEW_MODE=webrtc` (`tests/integration/preview.sh`); in the default mode `jpeg` the URL is not used. |
| PRV-2 | met | `tests/integration/preview.sh`. |
| PRV-3 | met | RTSP over TCP (specification §8.6). |
| PRV-4 | met | `<PREVIEW_PATH_PREFIX>/mosaic`. |
| PRV-5 | met | The page uses the two settings; only the built-in server is addressed by the host name of the page. |
| PRV-6 | met | One H.264 mosaic for all pictures; no audio in the preview. |
| PRV-7 | gap | SHOULD: in WebRTC mode the mosaic is published all the time. |
| PRV-8 | met | Not part of readiness; `/statusz` has the error. |
| WID-1 | met | `tests/unit/test_preview.cpp`. |
| WID-2 | met | `transport`, `clip-list`, `playlist-editor`, `timeline`. |
| WID-3 | met | Default `'self'`; an invalid value exits 78 (tested with the image). |
| WID-4 | met | `tests/unit/test_preview.cpp` "widgets: the list with CORS for listed origins". |
| WID-5 | met | 400, 404, and 405 with `Allow: GET` on `/widgets` (tested with the image). |
| WID-6 | met | `web/src/components/WidgetPage.vue`. |
| WID-7 | met | The sizes are in README "Widgets". Not checked by a test. |
| WID-8 | gap | The size of the targets was not measured. |
| WID-9 | met | `WidgetPage.vue` says "Live updates lost" and connects again. Not checked by a test. |
| WID-10 | gap | SHOULD: the playlist editor removes an entry and saves without a question. |
| WID-11 | met | There is no login. |
| WID-12 | met | New parameters (`clip`, `presets`) are optional. |
| TAL-1 | met | TSL 5.0 over UDP, and over TCP with the DLE/STX wrapper (`tests/unit/test_tally.cpp`). |
| TAL-2 | not applicable | For a vision mixer. |
| TAL-3 | not applicable | For a vision mixer. |
| TAL-4 | not applicable | For a vision mixer. |
| TAL-5 | not applicable | For a vision mixer. |
| TAL-6 | met | `TSL_UDP_PORT`; README "Tally (TSL)": display i is channel i + 1, or `TSL_MAP`. |
| TAL-7 | not applicable | No signal is passed through. |
| SEC-1 | met | uid 1000 in the image; tested with uid 12345. |
| SEC-2 | met | Tested with all capabilities dropped and `no-new-privileges`, on CPU and GPU. |
| SEC-3 | met | Tested with a read-only root file system; `/tmp` 16 MiB. |
| SEC-4 | not applicable | It writes its output domain into the MXL root. |
| SEC-5 | met | `REPLAY_UPLOAD_MAX_MB`; the body goes to a file with a name of the replay's own (`tests/unit/test_upload_stream.cpp`). |
| RES-1 | met | README: about 6 cores for 4 cameras and 4 blending channels at 1080p50 on 2× Xeon Gold 6136. Memory of the flows: README "What an instance writes and needs". |
| RES-2 | met | No fixed CPUs. |
| RES-3 | not applicable | There are no memory checks. |
| RES-4 | met | No CPU flags beyond the x86-64 baseline in the build. |
| RES-5 | met | Ordinary threads; nothing prevents exclusive CPUs. |
| RES-6 | met | README "What an instance writes and needs". |
| RT-1 | not applicable | No real-time scheduling. |
| RT-2 | not applicable | No real-time scheduling. |
| RT-3 | not applicable | No real-time scheduling. |
| RT-4 | not applicable | No real-time scheduling. |
| RT-5 | not applicable | No real-time scheduling. |
| GPU-1 | met | Optional (README); 264 to 272 MiB with one channel, measured on an NVIDIA A16 (`CHANGELOG.md` 1.8.6). |
| GPU-2 | met | Without a GPU `interpolate` becomes `blend`; `mxl_replay_info{backend}` shows the active path. |
| GPU-3 | gap | Works on a shared GPU (README, `CHANGELOG.md` 1.8.x), and no NVENC encodes with x264. The export of a finished clip leaves the GPU to the other outputs (specification §7.1). A full GPU was not tested. |
| CLS-1 | not applicable | Not a gateway. |
| CLS-2 | not applicable | Not a permanent function. |
| CLS-3 | not applicable | Not a gateway. |
| CLS-4 | not applicable | Not a gateway. |
| CLS-5 | not applicable | Not a gateway. |
| CLS-6 | not applicable | Not a replication agent. |
| REL-1 | met | A version that already has a tag in the registry is refused (`.github/workflows/container.yaml`). |
| REL-2 | met | `CHANGELOG.md`. |
| REL-3 | met | `.github/workflows/container.yaml`, `docker/Dockerfile`. |
| REL-4 | met | A tag builds the image only after all unit and integration tests passed on its commit (`.github/workflows/container.yaml`; the workflow itself was not run with a tag yet). |
| REL-5 | met | `tests/integration/replay.sh`, `tests/integration/nmos_state.py`. |
| REL-6 | met | README, `CHANGELOG.md`, licences (`THIRD_PARTY_LICENSES.md`, texts in the image), `deploy/`. |
| REL-7 | met | Examples use documentation addresses. The history of the repository is not rewritten. |
| REL-8 | gap | The release has tag, image digest and notes. Commit, MXL commit, rollback and hardware tests are not listed for every release. |
| REL-9 | met | In `CHANGELOG.md`. |
| PLT-1 | not applicable | For the platform. |
| PLT-2 | not applicable | For the platform. |
| PLT-3 | not applicable | For the platform. |
| PLT-4 | not applicable | For the platform. |
| PLT-5 | not applicable | For the platform. |
| PLT-6 | not applicable | For the platform. |
| PLT-7 | not applicable | For the platform. |
| PLT-8 | not applicable | For the platform. |
| PLT-9 | not applicable | For the platform. |
| PLT-10 | not applicable | For the platform. |
| PLT-11 | not applicable | For the platform. |
