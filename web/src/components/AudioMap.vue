<script setup>
// Which channel of an uploaded file plays on which output channel (1.12.0): a list with one file channel, or -1 for
// silence, per channel of the layout.
import { computed } from "vue";
import { state } from "../store.js";

const props = defineProps({ modelValue: { type: Array, required: true }, channels: { type: Number, required: true } });
const emit = defineEmits(["update:modelValue"]);
const tracks = computed(() => state.status?.audio_tracks || []);
function set(from, values) {
  const map = [...props.modelValue];
  values.forEach((v, i) => (map[from + i] = v));
  emit("update:modelValue", map);
}
// A whole track from file channel `first` on.
const setTrack = (t, first) => set(t.first, t.channels.map((_, i) => (first >= 0 && first + i < props.channels ? first + i : -1)));
</script>

<template>
  <table class="audio-map">
    <tbody>
      <tr v-for="t in tracks" :key="t.key">
        <th>{{ t.label }}</th>
        <td>
          <select aria-label="Whole track" :title="`The whole track ${t.label} from this channel of the file on`" value="" @change="(setTrack(t, Number($event.target.value)), ($event.target.value = ''))">
            <option value="" disabled>set…</option>
            <option value="-1">silent</option>
            <option v-for="n in channels" :key="n" :value="n - 1">from {{ n }}</option>
          </select>
        </td>
        <td>
          <label v-for="(c, i) in t.channels" :key="c">
            {{ c }}
            <select :value="modelValue[t.first + i] ?? -1" :aria-label="`${t.label} ${c}`" @change="set(t.first + i, [Number($event.target.value)])">
              <option :value="-1">–</option>
              <option v-for="n in channels" :key="n" :value="n - 1">{{ n }}</option>
            </select>
          </label>
        </td>
      </tr>
    </tbody>
  </table>
</template>
