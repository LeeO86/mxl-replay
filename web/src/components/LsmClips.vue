<script setup>
// The clip list of the LSM page (SPECIFICATION.md §8.2, 1.12.0): a playlist in short form and the recorded clips.
// Drag to reorder the playlist or to add a clip; every change is saved at once. A click on a clip is a shotbox
// click on the selected channel (cue, play, pause). Everything else of a playlist is on the Playlists page.
import { computed, ref, watch } from "vue";
import { api, fmtNs, playNs, serial } from "../api.js";
import { act, active, cameraLabel, clipsById, refreshLists, refreshStatus, state } from "../store.js";

const KEY = "mxl-replay.lsm-playlist";
function stored() {
  try {
    return localStorage.getItem(KEY) || "";
  } catch {
    return "";
  }
}

const picked = ref(stored());
const entries = ref([]); // as the server has them: their other fields are sent back unchanged
const busy = ref(false);

const playlist = computed(() => state.playlists.find((p) => p.id === picked.value) || null);
const newest = computed(() => [...state.clips].sort((a, b) => serial(b.id) - serial(a.id)));
const current = (i) => active.value && !active.value.live && active.value.playlist === picked.value && active.value.playlist_index === i;

async function load() {
  const id = picked.value;
  if (!id) {
    entries.value = [];
    return;
  }
  const answer = await act(() => api.get(`/api/v1/playlists/${encodeURIComponent(id)}`));
  if (answer && id === picked.value) entries.value = answer.entries;
}
watch(
  () => state.playlists.map((p) => p.id).join(),
  () => {
    if (!playlist.value) picked.value = state.playlists[0]?.id || "";
  },
  { immediate: true },
);
watch(picked, (id) => {
  try {
    localStorage.setItem(KEY, id);
  } catch {
    /* the choice is only kept for this tab */
  }
});
// The list answer has no entry settings: read the playlist again when it is picked or was changed elsewhere.
watch(
  () => `${picked.value} ${playlist.value?.duration_ns} ${(playlist.value?.clip_ids || []).join()}`,
  () => {
    if (!busy.value) load();
  },
  { immediate: true },
);

/** Changes the newest server state, so that a change made elsewhere meanwhile is not overwritten. */
async function change(edit) {
  if (busy.value) return;
  busy.value = true;
  const path = `/api/v1/playlists/${encodeURIComponent(picked.value)}`;
  await act(async () => {
    const list = (await api.get(path)).entries;
    edit(list);
    await api.put(path, { entries: list });
    await refreshLists();
  });
  await load();
  busy.value = false;
}

const newEntry = (id) => ({ clip_id: id, speed: clipsById.value[id]?.speed > 0 ? clipsById.value[id].speed : 1, end: "next", auto_advance: true });
async function insert(id, at) {
  if (!picked.value) {
    const created = await act(() => api.post("/api/v1/playlists", { name: "LSM", clips: [] }));
    if (!created) return;
    await refreshLists();
    picked.value = created.id;
  }
  await change((list) => list.splice(at, 0, newEntry(id)));
}
function move(from, to) {
  const at = from < to ? to - 1 : to;
  if (at === from) return;
  const id = entries.value[from]?.clip_id;
  return change((list) => {
    if (list[from]?.clip_id === id) list.splice(at, 0, ...list.splice(from, 1));
  });
}
function remove(i) {
  const id = entries.value[i]?.clip_id;
  return change((list) => {
    if (list[i]?.clip_id === id) list.splice(i, 1);
  });
}

// What is dragged: { from } an entry of the playlist, or { clip } a recorded clip. `over` is the place it would go to.
let dragged = null;
const over = ref(-1);
function start(event, what) {
  dragged = what;
  event.dataTransfer.effectAllowed = "move";
  event.dataTransfer.setData("text/plain", what.clip);
}
function drop() {
  const at = over.value;
  const what = dragged;
  end();
  if (!what || at < 0) return;
  if (what.from != null) move(what.from, at);
  else insert(what.clip, at);
}
function end() {
  dragged = null;
  over.value = -1;
}
function hover(event, i) {
  if (!dragged) return;
  event.preventDefault();
  const box = event.currentTarget.getBoundingClientRect();
  over.value = event.clientY > box.top + box.height / 2 ? i + 1 : i;
}
function hoverList(event) {
  if (!dragged) return;
  event.preventDefault();
  over.value = entries.value.length;
}

async function click(id) {
  if (await act(() => api.post(`/api/v1/shotbox/${encodeURIComponent(id)}`, { channel: state.channel }))) refreshStatus();
}
async function play() {
  if (await act(() => api.post(`/api/v1/playlists/${encodeURIComponent(picked.value)}/play`, { channel: state.channel }))) refreshStatus();
}
</script>

<template>
  <div class="panel lsm-clips">
    <h3>
      Playlist
      <select v-model="picked" aria-label="Playlist">
        <option v-if="!state.playlists.length" value="">None yet: drag a clip here</option>
        <option v-for="p in state.playlists" :key="p.id" :value="p.id">{{ p.name }}</option>
      </select>
      <button class="btn small" :disabled="!entries.length" title="Play the playlist from its first clip" @click="play">Play</button>
    </h3>
    <div class="list" :class="{ 'over-end': over === entries.length }" @dragover.self="hoverList" @dragleave.self="over = -1" @drop.prevent="drop">
      <div v-if="!entries.length" class="muted small" @dragover="hoverList">Drag clips from the list below to here.</div>
      <div
        v-for="(e, i) in entries"
        :key="`${i}-${e.clip_id}`"
        class="widget-entry"
        :class="{ dim: !clipsById[e.clip_id], current: current(i), over: over === i }"
        draggable="true"
        @dragstart="start($event, { from: i, clip: e.clip_id })"
        @dragover.stop="hover($event, i)"
        @dragend="end"
      >
        <span class="stripe" :style="{ background: clipsById[e.clip_id]?.colour || 'transparent' }"></span>
        <span class="idx num">{{ i + 1 }}</span>
        <img v-if="clipsById[e.clip_id]" class="wthumb" draggable="false" :src="`/api/v1/clips/${encodeURIComponent(e.clip_id)}/thumbnail.jpg?in=${clipsById[e.clip_id].in_ns}`" alt="" loading="lazy" @error="$event.target.style.visibility = 'hidden'" />
        <button class="pick" :disabled="!clipsById[e.clip_id]" title="Cue this clip, then play, then pause" @click="click(e.clip_id)">
          <div class="name">{{ clipsById[e.clip_id]?.name || `${e.clip_id} (deleted, skipped)` }}</div>
          <div v-if="clipsById[e.clip_id]" class="meta">{{ cameraLabel(clipsById[e.clip_id].camera) }} · <span class="num">{{ fmtNs(playNs(clipsById[e.clip_id], e.speed)) }}</span></div>
        </button>
        <button class="btn small danger" title="Remove from the playlist (the clip stays)" :aria-label="`Remove entry ${i + 1}`" @click="remove(i)">✕</button>
      </div>
    </div>
    <h3>Clips <span class="muted small">{{ newest.length }}</span></h3>
    <div class="list">
      <div v-if="!newest.length" class="muted small">No clips yet: mark IN and OUT, then create a clip.</div>
      <div v-for="c in newest" :key="c.id" class="widget-entry" draggable="true" @dragstart="start($event, { clip: c.id })" @dragend="end">
        <span class="stripe" :style="{ background: c.colour || 'transparent' }"></span>
        <img class="wthumb" draggable="false" :src="`/api/v1/clips/${encodeURIComponent(c.id)}/thumbnail.jpg?in=${c.in_ns}`" alt="" loading="lazy" @error="$event.target.style.visibility = 'hidden'" />
        <button class="pick" title="Cue this clip, then play, then pause" @click="click(c.id)">
          <div class="name">{{ c.name }}</div>
          <div class="meta">{{ cameraLabel(c.camera) }} · <span class="num">{{ fmtNs(c.out_ns - c.in_ns) }}</span></div>
        </button>
        <button class="btn small secondary" title="Add to the end of the playlist" :aria-label="`Add ${c.name} to the playlist`" @click="insert(c.id, entries.length)">+</button>
      </div>
    </div>
  </div>
</template>
