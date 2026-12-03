#pragma once

// Occlusion-query results on the render thread (cOcclusionQueryOGL::
// FetchResults, vftable slot 3, the same in both builds).
//
// The renderer's hierarchical culling (iRenderer CHC pass) tests nodes with
// GPU queries and, when it runs out of other work, spins on FetchResults
// until the GPU has answered (about 0.5 ms per waiting query, measured
// 2026-12-02). With ReuseOcclusion on, a CHC query still pending after a
// short deadline is answered from the node's last real result instead:
// - a node seen visible stays visible (safe: at worst some extra drawing);
// - a node seen hidden stays hidden, but only if that result came in the
//   previous frame (something coming into view can appear one frame late);
// - a node without a recent real result waits as before, so every node gets
//   a real result at least every other frame.
// Diagnostics (calls, "not ready" answers and waits per calling site) are
// collected whenever the hook is installed.

#include <Windows.h>

namespace atdd::occlusion {

// reuse: answer late CHC queries from history after deadlineUs microseconds.
void Install(HMODULE executable, bool reuse, unsigned int deadlineUs) noexcept;
// Render thread, once per presented frame.
void OnPresent() noexcept;
void Report();

} // namespace atdd::occlusion
