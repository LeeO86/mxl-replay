// Listening in the browser (SPECIFICATION.md §8.6): the audio monitor of the selected channel, one WHEP session. What it
// plays (the channel's output or a camera, and the track) is chosen here and set on the replay. The choice, like the
// volume, is kept in this browser and moves along when another channel is selected.
import { reactive, watch } from "vue";
import { loadMap, pageUrl, whep } from "./preview.js";
import { active, cameraLabel, channelPost, state } from "./store.js";

const STORAGE = "mxl-replay.listen";
function stored() {
  try {
    return JSON.parse(localStorage.getItem(STORAGE)) || {};
  } catch {
    return {};
  }
}
const saved = stored();
export const listen = reactive({ on: false, connected: false, camera: saved.camera || 0, track: saved.track || "", volume: saved.volume ?? 0.8 });

const tracks = () => state.status?.audio_tracks || [];
/** The chosen track; the first one when the saved one is not in the layout. */
export const listenTrack = () => tracks().find((t) => t.key === listen.track) || tracks()[0];
export const canListen = () => state.status?.preview?.mode === "webrtc";
export const listenLabel = () => `${listen.camera ? cameraLabel(listen.camera) : active.value?.label || ""} · ${listenTrack()?.label || ""}`;

const player = new Audio();
player.volume = listen.volume;
let session = null;

function close() {
  session?.close();
  session = null;
  listen.connected = false;
}
async function open() {
  close();
  const channel = active.value?.index;
  if (!listen.on || !channel) return;
  const mine = (session = { close() { this.closed = true; this.pc?.close(); } });
  const again = () => {
    if (mine.closed) return;
    close();
    setTimeout(() => listen.on && !session && open(), 2000);
  };
  try {
    const map = await loadMap();
    const monitor = map.monitors.find((m) => m.channel === channel);
    const { pc, stream } = await whep(pageUrl(monitor.whep, map.public?.whep), "audio");
    mine.pc = pc;
    if (mine.closed) return pc.close();
    pc.onconnectionstatechange = () => {
      if (mine.closed) return;
      listen.connected = pc.connectionState === "connected";
      if (["failed", "disconnected", "closed"].includes(pc.connectionState)) again();
    };
    listen.connected = pc.connectionState === "connected";
    player.srcObject = stream;
    await player.play();
  } catch {
    again();
  }
}
function select() {
  const track = listenTrack();
  if (!listen.on || !track) return;
  // A camera that no longer exists: back to the output.
  const camera = state.status.cameras.some((c) => c.index === listen.camera) ? listen.camera : 0;
  const now = active.value?.monitor;
  if (now && (now.camera !== camera || now.track !== track.key)) channelPost("monitor", { camera, track: track.key });
}

// Lists of getters: one getter that returns a list would run at every status (ten times a second).
const channel = () => active.value?.index;
watch([() => listen.on, channel], open);
watch([() => listen.on, () => listen.camera, () => listen.track, channel], select);
watch(
  () => [listen.camera, listen.track, listen.volume],
  () => {
    player.volume = listen.volume;
    try {
      localStorage.setItem(STORAGE, JSON.stringify({ camera: listen.camera, track: listen.track, volume: listen.volume }));
    } catch {
      /* kept for this tab only */
    }
  },
);

/** Listens to a track of a camera, or of the output (camera 0); the same one again switches off. */
export function listenTo(camera, key) {
  if (!canListen()) return;
  const same = listen.on && listen.camera === camera && listenTrack()?.key === key;
  listen.camera = camera;
  listen.track = key;
  listen.on = !same;
}
export function toggleListen() {
  if (canListen()) listen.on = !listen.on;
}
export function nextTrack() {
  const all = tracks();
  if (!canListen() || !all.length) return;
  listen.track = all[(all.indexOf(listenTrack()) + 1) % all.length].key;
  listen.on = true;
}
/** Between the channel's output and the camera it shows. */
export function toggleSource() {
  if (!canListen()) return;
  listen.camera = listen.camera ? 0 : active.value?.camera || 0;
  listen.on = true;
}
