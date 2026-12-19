#pragma once
#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>

#include <cstring>

namespace ReaderUtils {
// Lazy PSRAM storage, reused for page turns and released with its reader.
struct DeferredGrayscalePlanes {
  HeapByteBuffer lsb;
  HeapByteBuffer msb;
  size_t bytes = 0;
};

// Two whole AA planes in PSRAM: render each plane once, either during a base
// refresh or before a combined presentation. False without room for both.
inline bool allocateDeferredGrayscalePlanes(const GfxRenderer& renderer, DeferredGrayscalePlanes& planes) {
  if (!psramHeapAvailable()) return false;
  constexpr size_t PSRAM_PLANE_RESERVE = 128 * 1024;
  const size_t planeBytes = static_cast<size_t>(renderer.getDisplayWidthBytes()) * renderer.getDisplayHeight();
  if (planes.bytes == planeBytes && planes.lsb && planes.msb) return true;
  planes = {};
  auto& lsb = planes.lsb;
  auto& msb = planes.msb;
  const auto psram = byteHeapSnapshot(MemoryPool::Psram);
  if (psram.free < 2 * planeBytes + PSRAM_PLANE_RESERVE || psram.largest < planeBytes) return false;
  lsb = makePsramByteBufferNoThrow(planeBytes);
  if (lsb) msb = makePsramByteBufferNoThrow(planeBytes);
  if (!lsb || !msb) {
    LOG_ERR("READER", "Deferred grayscale allocation failed; using blocking pass");
    lsb.reset();
    msb.reset();
    return false;
  }
  planes.bytes = planeBytes;
  return true;
}

template <typename Renderer, typename PlaneFn>
bool renderDeferredGrayscalePlanes(Renderer& renderer, uint8_t* lsb, uint8_t* msb, const size_t planeBytes,
                                   const bool singleToneTextAA, PlaneFn&& renderPlane) {
  if constexpr (requires { renderer.beginGrayPairTarget(lsb, msb, 0, renderer.getDisplayHeight()); }) {
    // Single-pass rasterization: populates both planes in one traversal, or
    // zeroes LSB and writes only light-gray pixels to MSB when single-tone AA
    // is active (e.g. EEGO A4 default !twoToneTextAA).
    renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
    if (singleToneTextAA) {
      memset(lsb, 0x00, planeBytes);
      renderer.beginGrayPairTarget(nullptr, msb, 0, renderer.getDisplayHeight());
    } else {
      renderer.beginGrayPairTarget(lsb, msb, 0, renderer.getDisplayHeight());
    }
    renderer.clearScreen(0x00);
    const bool ok = renderPlane();
    renderer.endGrayPairTarget();
    return ok;
  } else {
    if (singleToneTextAA) {
      memset(lsb, 0x00, planeBytes);
      renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
      renderer.beginStripTarget(msb, 0, renderer.getDisplayHeight());
      renderer.clearScreen(0x00);
      const bool ok = renderPlane();
      renderer.endStripTarget();
      return ok;
    }
    bool ok = true;
    for (const auto mode : {GfxRenderer::GRAYSCALE_LSB, GfxRenderer::GRAYSCALE_MSB}) {
      if (!ok) break;
      renderer.setRenderMode(mode);
      renderer.beginStripTarget(mode == GfxRenderer::GRAYSCALE_LSB ? lsb : msb, 0, renderer.getDisplayHeight());
      renderer.clearScreen(0x00);
      ok = renderPlane();
      renderer.endStripTarget();
    }
    return ok;
  }
}

// Separate-base drivers refresh BW while both AA planes render into PSRAM.
// Combined drivers stage BW and AA before presenting once. Reuse these full
// planes there too, avoiding repeated text traversal for each 80-row strip.
// The framebuffer stays untouched, so no BW snapshot/restore. renderPlane()
// draws one plane (clearScreen(0x00) already done, render mode set) and
// returns false on failure, which drops the gray pass. Returns false, with
// nothing displayed, on cleanup turns or when the panel/PSRAM cannot use this path:
// the caller takes its blocking path.
template <typename Renderer, typename PlaneFn>
bool displayDeferredGrayscale(Renderer& renderer, int& pagesUntilFullRefresh, DeferredGrayscalePlanes& planes,
                              PlaneFn&& renderPlane, const bool singleToneTextAA = false) {
  if (pagesUntilFullRefresh <= 1) return false;
  const bool combined = renderer.combinesGrayscaleBase();
  if (!combined && !renderer.supportsDeferredGrayscaleBase()) return false;
  if (!allocateDeferredGrayscalePlanes(renderer, planes)) return false;
  auto& lsb = planes.lsb;
  auto& msb = planes.msb;
  if (combined) {
    LOG_DBG("READER", "Combined grayscale: preparing full-page planes");
    renderer.displayGrayscaleBase(HalDisplay::FAST_REFRESH);
  } else {
    LOG_DBG("READER", "Deferred grayscale: preparing planes during base refresh");
    renderer.displayGrayscaleBaseAsync(HalDisplay::FAST_REFRESH);
  }
  pagesUntilFullRefresh--;
  const bool ok = renderDeferredGrayscalePlanes(renderer, lsb.get(), msb.get(), planes.bytes, singleToneTextAA,
                                                static_cast<PlaneFn&&>(renderPlane));
  renderer.setRenderMode(GfxRenderer::BW);
  if (!combined) renderer.waitRefreshComplete();
  if (ok) {
    renderer.copyGrayscalePlanes(lsb.get(), msb.get());
    renderer.displayGrayBuffer();
  }
  renderer.cleanupGrayscaleWithFrameBuffer();
  return true;
}

}  // namespace ReaderUtils
