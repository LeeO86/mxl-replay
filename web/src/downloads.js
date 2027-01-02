// Downloads (SPECIFICATION.md §7.1, 1.12.0): the replay makes a clip or a playlist into one MXF file, one at a time
// for everybody. Its state is in the status; the page that asked for it saves the file as soon as it is ready.
import { computed, ref, watch } from "vue";
import { api } from "./api.js";
import { act, refreshStatus, state } from "./store.js";

export const download = computed(() => state.status?.download || null);
// What the download dialog asks about: { kind: "clips" | "playlists", id, name }, or null.
export const asked = ref(null);
let mine = "";

// `body`: { kind: "original" } or { kind: "finished", channel }.
export async function startDownload({ kind, id }, body) {
  const made = await act(() => api.post(`/api/v1/${kind}/${encodeURIComponent(id)}/download`, body));
  if (!made) return;
  mine = made.id;
  refreshStatus();
}
export function saveDownload(id) {
  const a = document.createElement("a");
  a.href = `/api/v1/downloads/${encodeURIComponent(id)}`;
  a.download = "";
  a.click();
}
export async function removeDownload(id) {
  await act(() => api.del(`/api/v1/downloads/${encodeURIComponent(id)}`));
  refreshStatus();
}
watch(
  () => `${download.value?.id} ${download.value?.state}`,
  () => {
    const d = download.value;
    if (!d || d.id !== mine || d.state === "running") return;
    mine = "";
    if (d.state === "ready") saveDownload(d.id);
  },
);
