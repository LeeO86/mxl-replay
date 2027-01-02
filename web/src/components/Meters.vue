<script setup>
// Peak meters of a camera or a channel output, grouped by audio track (-60 to 0 dBFS). A click on a track listens to it.
import { computed } from "vue";
import { canListen, listen, listenTo, listenTrack } from "../listen.js";
import { state } from "../store.js";

const props = defineProps({
  levels: { type: Array, default: () => [] },
  camera: { type: Number, default: 0 }, // 0: the selected channel's output
  name: { type: String, default: "" },
});
const tracks = computed(() => state.status?.audio_tracks || []);
const heard = (track) => listen.on && listen.camera === props.camera && listenTrack()?.key === track.key;
const height = (level) => `${Math.max(0, Math.min(100, ((level ?? -99) + 60) / 0.6))}%`;
const title = (track) =>
  `${props.name} ${track.label} (${track.format}): ${track.channels.map((c, i) => `${c} ${Math.round(props.levels[track.first + i] ?? -99)}`).join(", ")} dBFS${canListen() ? " – click to listen" : ""}`;
</script>

<template>
  <div class="meters" role="group" :aria-label="`${name} audio levels`">
    <button v-for="t in tracks" :key="t.key" type="button" class="meter" :class="{ heard: heard(t) }" :aria-pressed="heard(t)" :aria-label="`Listen to ${name} ${t.label}`" :title="title(t)" :style="{ flexGrow: t.channels.length + 2 }" @click="listenTo(camera, t.key)">
      <span class="bars">
        <span v-for="(c, i) in t.channels" :key="c" class="bar"><span :style="{ clipPath: `inset(calc(100% - ${height(levels[t.first + i])}) 0 0 0)` }"></span></span>
      </span>
      <span class="meter-name">{{ t.label }}</span>
    </button>
  </div>
</template>
