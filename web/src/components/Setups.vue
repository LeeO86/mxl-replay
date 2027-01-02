<script setup>
// Saved setups (SPECIFICATION.md §8.3, 1.12.0): how an operator works, under a name on the replay: every channel's
// modes, the jog sound, the keyboard map and what is listened to. No clips, no labels, no NMOS or container settings.
import { onMounted, ref } from "vue";
import { api } from "../api.js";
import { keymap, setKeys } from "../keys.js";
import { listen } from "../listen.js";
import { act, channelPost, channels, refreshStatus, state } from "../store.js";

const KIND = "mxl-replay-setup";
const names = ref([]);
const picked = ref("");
const name = ref("");
const message = ref("");
const picker = ref(null);
const path = (n) => `/api/v1/setups?name=${encodeURIComponent(n)}`;

async function refresh(select = picked.value) {
  const list = await act(() => api.get("/api/v1/setups"));
  if (!list) return;
  names.value = list;
  picked.value = list.includes(select) ? select : list[0] || "";
}
onMounted(refresh);

function current() {
  return {
    kind: KIND,
    version: 1,
    channels: channels.value.map((c) => ({ motion: c.motion, audio: c.audio, timecode: c.tc_mode, play_on_tally: c.play_on_tally, lock: c.lock })),
    jog_audio: state.status.jog_audio,
    keys: { ...keymap },
    listen: { camera: listen.camera, track: listen.track, volume: listen.volume },
  };
}
async function store(n, doc) {
  message.value = "";
  if (names.value.includes(n) && !confirm(`Replace the setup "${n}"?`)) return;
  if (!(await act(() => api.put(path(n), doc)))) return;
  message.value = `Saved "${n}".`;
  name.value = "";
  await refresh(n);
}
async function load() {
  message.value = "";
  const n = picked.value;
  const doc = await act(() => api.get(path(n)));
  if (!doc) return;
  // A setup of a replay with more channels: the channels that are here.
  for (const [i, c] of channels.value.entries()) {
    const saved = doc.channels?.[i];
    if (!saved) continue;
    if (!(await channelPost("mode", { motion: saved.motion, audio: saved.audio, timecode: saved.timecode }, c.index))) return;
    await channelPost("play-on-tally", { enable: !!saved.play_on_tally }, c.index);
    if (c.index > 1) await channelPost("lock", { enable: !!saved.lock }, c.index);
  }
  if (doc.jog_audio != null) await act(() => api.post("/api/v1/jog-audio", { enable: !!doc.jog_audio }));
  if (doc.keys) setKeys(doc.keys);
  if (doc.listen) Object.assign(listen, { camera: doc.listen.camera || 0, track: doc.listen.track || "", volume: doc.listen.volume ?? listen.volume });
  await refreshStatus();
  if (!state.error) message.value = `"${n}" is in use.`;
}
async function remove() {
  if (!confirm(`Delete the setup "${picked.value}"?`)) return;
  message.value = "";
  if (await act(() => api.del(path(picked.value)))) refresh();
}
async function toFile() {
  const doc = await act(() => api.get(path(picked.value)));
  if (!doc) return;
  const a = document.createElement("a");
  a.href = URL.createObjectURL(new Blob([JSON.stringify({ name: picked.value, ...doc }, null, 2) + "\n"], { type: "application/json" }));
  a.download = `${picked.value}.json`;
  a.click();
  URL.revokeObjectURL(a.href);
}
async function fromFile(event) {
  const file = event.target.files?.[0];
  event.target.value = "";
  if (!file) return;
  let doc = null;
  try {
    doc = JSON.parse(await file.text());
  } catch {
    /* said below */
  }
  if (doc?.kind !== KIND) {
    state.error = `${file.name} is not a setup of this replay.`;
    return;
  }
  const { name: n, ...rest } = doc;
  store(String(n || file.name.replace(/\.json$/i, "")).slice(0, 60), rest);
}
</script>

<template>
  <div class="panel">
    <h3>Setups</h3>
    <p class="note">The channel modes and play on red light of every channel, the jog sound, your keys and what you listen to, kept on the replay under a name. Load one on any browser.</p>
    <div class="row" style="align-items: flex-end">
      <div style="flex: 2">
        <label for="setup-pick">Saved</label>
        <select id="setup-pick" v-model="picked" :disabled="!names.length">
          <option v-if="!names.length" value="">None yet</option>
          <option v-for="n in names" :key="n" :value="n">{{ n }}</option>
        </select>
      </div>
      <button class="btn" style="flex: none" :disabled="!picked" @click="load">Load</button>
      <button class="btn secondary" style="flex: none" :disabled="!picked" @click="toFile">Export</button>
      <button class="btn danger" style="flex: none" :disabled="!picked" @click="remove">Delete</button>
    </div>
    <form class="row" style="align-items: flex-end" @submit.prevent="store(name.trim(), current())">
      <div style="flex: 2">
        <label for="setup-name">Save what is set now as</label>
        <input id="setup-name" v-model="name" maxlength="60" placeholder="for example: Football, Anna" />
      </div>
      <button class="btn" type="submit" style="flex: none" :disabled="!name.trim() || !state.status">Save</button>
      <button class="btn secondary" type="button" style="flex: none" @click="picker.click()">Import a file</button>
      <input ref="picker" type="file" accept="application/json,.json" hidden @change="fromFile" />
    </form>
    <div v-if="message" class="msg ok">{{ message }}</div>
  </div>
</template>
