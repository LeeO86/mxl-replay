<script setup>
// Download (SPECIFICATION.md §7.1): the original recording, or the finished clip as a channel would play it. That
// channel's output stops while the finished clip is made.
import { computed, ref, watch } from "vue";
import { asked, download, startDownload } from "../downloads.js";
import { channels, state } from "../store.js";

const dialog = ref(null);
const kind = ref("original");
const channel = ref(1);
const label = computed(() => channels.value.find((c) => c.index === channel.value)?.label);

watch(asked, (what) => {
  if (!what) {
    dialog.value.close();
    return;
  }
  kind.value = "original";
  channel.value = state.channel;
  dialog.value.showModal();
});

function start() {
  startDownload(asked.value, kind.value === "finished" ? { kind: "finished", channel: channel.value } : { kind: "original" });
  asked.value = null;
}
</script>

<template>
  <dialog ref="dialog" @close="asked = null">
    <form @submit.prevent="start">
      <h3>Download {{ asked?.name }}</h3>
      <label class="check"><input v-model="kind" type="radio" name="download-kind" value="original" /> Original recording</label>
      <div class="note">The pictures as recorded: 100 % speed, cuts, no aux track. Every output plays on.</div>
      <label class="check"><input v-model="kind" type="radio" name="download-kind" value="finished" /> Finished clip</label>
      <div class="note">As on air: speeds, interpolated slow motion, transitions and the aux track. Sound below 100 % as the channel plays it.</div>
      <template v-if="kind === 'finished'">
        <label for="download-channel">Output that makes it</label>
        <select id="download-channel" v-model="channel">
          <option v-for="c in channels" :key="c.index" :value="c.index">{{ c.label }}</option>
        </select>
        <div class="warnbox">{{ label }} stops now. Its output shows “Exporting…” without sound until the file is ready or cancelled.</div>
      </template>
      <div class="note">One MXF file ({{ download?.codec }}) with every audio channel.</div>
      <div class="actions">
        <button type="button" class="btn secondary" @click="asked = null">Cancel</button>
        <button type="submit" class="btn" :class="{ danger: kind === 'finished' }">{{ kind === "finished" ? `Stop ${label} and export` : "Download" }}</button>
      </div>
    </form>
  </dialog>
</template>
