// scfa-re: Supreme Commander: Forged Alliance engine reconstruction.
// Copyright (c) 2025-2026 Draiget and contributors. SPDX-License-Identifier: AGPL-3.0-or-later
#include "scfa/gal/PipelineDefer.h"
#include "platform/EnvNames.h"
#include "moho/app/NetworkPanel.h"
#include "moho/app/AppPrivate.h"
#include "moho/render/AmbientOcclusionRenderer.h"
#include "moho/render/RangeFieldRenderer.h"
#include "moho/render/RayScene.h"
#include "moho/render/Atmosphere.h"
#include "moho/render/BounceLight.h"
#include "moho/render/GrassCover.h"
#include "moho/render/GroundInterface.h"
#include "moho/render/HiddenUnits.h"
#include "moho/render/DynamicLights.h"
#include "moho/render/LightLayer.h"
#include "moho/render/FxaaRenderer.h"
#include "moho/render/TemporalAA.h"
#include "moho/render/PostRenderer.h"
#include "moho/render/EffectCover.h"
#include "moho/render/HdrRenderer.h"
#include "moho/render/RenderScale.h"
#include "moho/render/SmaaRenderer.h"
#include "moho/render/SkySim.h"
#include "moho/render/Weather.h"
#include "moho/render/environment/Environment.h"
#include "moho/render/UiBackdrop.h"
#include "moho/render/WideBloomRenderer.h"
#include "moho/particles/ParticleLowRes.h"
#include "moho/render/lighting/ModernLighting.h"
#include "moho/render/lights/LightBinding.h"
#include "moho/render/lights/LightDebugView.h"
#include "moho/render/lights/LightFeeds.h"
#include "moho/render/lights/PropsMaterialPatch.h"
#include "moho/render/HitMarks.h"
#include "moho/render/ShieldRipples.h"
#include "moho/render/WreckGround.h"
#include "moho/render/lights/WreckGlowPatch.h"
#include "moho/mesh/MeshBoneEffectPatch.h"
#include "moho/render/GeometryDebug.h"
#include "moho/render/PerformanceHooks.h"
#include "moho/sim/STIMap.h"
#include "moho/terrain/TerrainDecalEarlyOut.h"
#include "moho/terrain/TerrainTessellation.h"
#include "moho/terrain/water/TerrainWaterLevels.h"
#include "moho/terrain/water/WaterBodySurfaces.h"
#include "moho/terrain/water/WaterMeshFeed.h"
#include "moho/terrain/water/WaterOcean.h"
#include "moho/terrain/water/WaterQuality.h"
#include "moho/terrain/water/WaterReflections.h"
#include "moho/terrain/water/WaterSimulation.h"
#include "moho/terrain/water/Waterfall.h"
#include "moho/ui/EMauiKeyCodeTypeInfo.h"
#include "moho/ui/UiRuntimeTypes.h"
#include "moho/unit/core/UserUnit.h"
#include "platform/NanSign.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <optional>

namespace
{
  /*
   * Rebinds one `shared_ptr<TerrainCommon>` from a raw pointer and releases
   * prior ownership. The real `boost::shared_ptr<TerrainCommon>::reset(T*)`
   * this delegates to internally constructs a fresh `shared_count(T*)` control
   * block before releasing the old one; this single call covers both.
   *
   * Callers call `mTerrain.reset(IRenTerrain::Create())`.
   */

  // Added in our engine implementation: whether a world view drew on the head this frame; without one (the menus)
  // the glass panels have nothing behind them to blur.
  bool gWorldDrawnThisFrame = false;
} // namespace

bool moho::gViewportLeaveKeepsFocus = false;
void (*moho::gViewportBeforeFrame)(int head) = nullptr;
moho::IRenderWorldView* moho::gViewportOnlyView = nullptr;

// ---------------------------------------------------------------------------
// WRenViewport construction
// ---------------------------------------------------------------------------

BEGIN_EVENT_TABLE(
  moho::WRenViewport,
  moho::WD3DViewport
)
EVT_ENTER_WINDOW(
  moho::WRenViewport::OnMouseEnter
)
EVT_LEAVE_WINDOW(
  moho::WRenViewport::OnMouseLeave
)
END_EVENT_TABLE()

/**
 * The members construct in order - the bloom pair through the eh vector iterator, MapImager and Silhouette inline - the
 * screen/head block is left as it is, and the head count comes from the second-head flag.
 */
moho::WRenViewport::WRenViewport(
  ShellWindow* const parent,
  const scfa::StrArg title,
  const ShellSize& size,
  const bool hasSecondHead
)
  : WD3DViewport(parent, title, kShellDefaultPosition, size)
  , mHasSecondaryHead(hasSecondHead)
  , mSession(nullptr)
  , mCam(nullptr)
{
  mNumHeads = mHasSecondaryHead ? 2 : 1;
}

/**
 * Nothing of its own: the members go in reverse order (the font's counted pointer first), then ~WD3DViewport. The
 * deleting destructor is the compiler's.
 */
moho::WRenViewport::~WRenViewport() = default;
namespace moho
{
  extern bool ren_Fx;
  extern bool ren_Terrain;
  // Added in our engine implementation (the map editor's mesh terrain): false skips only the height field's
  // surface; the shadow pass then leaves its depth out too.
  bool ren_TerrainSurface = true;
  extern bool ren_ShowSkeletons;
  extern bool ren_Water;
  extern bool ren_Reflection;
  extern bool ren_SkyDome;
  extern bool ren_Oblivion;
  extern bool ren_Bloom;
  extern bool ren_ShowNormals;
  extern bool fog_DistanceFog;
  extern float fog_OffsetMultiplier;
  extern bool ren_PlayableBoundary;
  extern bool ren_FogOfWar;
  extern bool ren_FogOfWarHidden;

  // Save/restore triple read and cleared by WRenViewport::RenderPreviewImage
  // around the strategic-map preview render pass, alongside
  // ren_Ui/ren_Fx/fog_DistanceFog/ren_Shadows above. Defined (with
  // byte-verified defaults) in RuntimeTuningGlobals.cpp.
  extern bool ren_WorldBorder; // true by default
  extern bool ren_Select;      // true by default
  extern bool ren_fog;         // true by default
  extern bool ren_Shadows;     // true by default
  extern float ren_ShadowCoeff;
  extern std::int32_t shadow_Fidelity;
} // namespace moho

/**
 * Toggles skeleton-debug rendering and mirrors that bool into the active
 * sim-driver sync option lane when a driver instance exists.
 */
void moho::REN_ShowSkeletons()
{
  const bool showSkeletons = !moho::ren_ShowSkeletons;
  moho::ren_ShowSkeletons = showSkeletons;

  if (ISTIDriver* const simDriver = moho::WLD_GetDriver(); simDriver != nullptr) {
    simDriver->SetSyncFilterOptionFlag(showSkeletons);
  }
}

moho::CWldMap* moho::sWldMap = nullptr;

void moho::REN_SetWldMap(
  CWldMap* const map
)
{
  sWldMap = map;
}

/**
 * Returns the terrain of the map the renderer draws: `sWldMap ? sWldMap->mTerrainRes: 0`.
 */
moho::IWldTerrainRes* moho::REN_GetTerrainRes()
{
  return sWldMap != nullptr ? sWldMap->mTerrainRes : nullptr;
}

/**
 * `new WRenViewport` with the size copied into a wxSize.
 */
moho::WD3DViewport* moho::REN_CreateGameViewport(
  ShellWindow* const parent,
  const scfa::StrArg title,
  const moho::math::Vector2i& size,
  const bool hasSecondHead
)
{
  return new WRenViewport(parent, title, ShellSize(size.X(), size.Y()), hasSecondHead);
}

/**
 * Returns the dynamic texture sheet RenderPreviewImage renders into.
 */
std::shared_ptr<moho::ID3DTextureSheet> moho::WRenViewport::GetPreviewImage()
{
  return mDynamicTextureSheet;
}

/**
 * Returns the primitive batcher.
 */
moho::CD3DPrimBatcher* moho::WRenViewport::GetPrimBatcher() const
{
  return mPrimBatcher.get();
}

/**
 * Once the GAL device is ready, focuses the first head's window so keyboard
 * input follows the mouse into the viewport.
 */
void moho::WRenViewport::OnMouseEnter(
  ShellMouseEvent& event
)
{
  (void)event;

  if (!scfa::gal::Device::IsReady()) {
    return;
  }

  scfa::gal::Device* const device = scfa::gal::Device::GetInstance();
  if (device == nullptr) {
    return;
  }

  scfa::gal::DeviceContext* const context = device->GetDeviceContext();
  if (context == nullptr || context->GetHeadCount() <= 0) {
    return;
  }

  const scfa::gal::Head& head = context->GetHead(0);
  if (head.mWindow != nullptr) {
    (void)::SetFocus(static_cast<HWND>(head.mWindow));
  }
}

/**
 * Once the GAL device is ready and there is a second head, focuses that
 * head's window as the mouse leaves the viewport.
 */
void moho::WRenViewport::OnMouseLeave(
  ShellMouseEvent& event
)
{
  (void)event;

  if (!scfa::gal::Device::IsReady() || gViewportLeaveKeepsFocus) {
    return;
  }

  scfa::gal::Device* const device = scfa::gal::Device::GetInstance();
  if (device == nullptr) {
    return;
  }

  scfa::gal::DeviceContext* const context = device->GetDeviceContext();
  if (context == nullptr || context->GetHeadCount() <= 1) {
    return;
  }

  const scfa::gal::Head& head = context->GetHead(1);
  if (head.mWindow != nullptr) {
    (void)::SetFocus(static_cast<HWND>(head.mWindow));
  }
}

/**
 * Re-adds `view` (on the active viewport) before the first entry of greater
 * depth, with a new terrain renderer created over the loaded map's terrain.
 */
void moho::WRenViewport::AddWorldView(
  IRenderWorldView* const view,
  const int head,
  const int depth
)
{
  WRenViewport* const viewport = moho::ren_Viewport;
  viewport->RemoveWorldView(view);

  fa::vector<SWorldViewInfo>& worldViews = viewport->mWorldViews;
  SWorldViewInfo* insertPos = worldViews.begin();
  while (insertPos != worldViews.end() && depth >= insertPos->mDepth) {
    ++insertPos;
  }

  SWorldViewInfo entry{};
  entry.mView = view;
  entry.mHead = head;
  entry.mDepth = depth;
  entry.mTerrain.reset(IRenTerrain::Create());
  if (entry.mTerrain) {
    (void)entry.mTerrain->Create(REN_GetTerrainRes());
  }

  worldViews.insert(insertPos, entry);
}

/**
 * Erases the first entry for `view`.
 */
void moho::WRenViewport::RemoveWorldView(
  IRenderWorldView* const view
)
{
  for (SWorldViewInfo* it = mWorldViews.begin(); it != mWorldViews.end(); ++it) {
    if (it->mView == view) {
      mWorldViews.erase(it);
      return;
    }
  }
}
namespace
{
  /**
   * Process-static frame-dump accumulation lane. That is exactly the lifetime of a file-static
   * `boost::shared_ptr<CD3DDynamicTextureSheet>` whose destructor runs at process exit, so it is modeled as one here.
   */
  std::shared_ptr<moho::CD3DDynamicTextureSheet>& RenDumpFrameSheetLane() noexcept
  {
    // Function-local static: constructed empty on first use and released once
    // at process exit.
    static std::shared_ptr<moho::CD3DDynamicTextureSheet> sDumpFrameSheet{};
    return sDumpFrameSheet;
  }

  // Frame-dump tuning/state globals owned by the render screenshot subsystem:
  // dump_Timestamp and dump_frameDumpName (both fa::string, empty by default).
  // The frame-dump console command fills them in; here they are only consumed
  // to build the output path.
} // namespace

namespace moho
{
  /**
   * Frame-dump countdown. Zero disables dumping; a positive value dumps one
   * frame per render and decrements toward zero; a negative value dumps
   * indefinitely (never decremented). Default 0 (byte-verified in .data).
   */
  int dump_frameRate = 0;

  /**
   * Monotonic index appended to each dumped frame's filename. Default 0.
   */
  int dump_outputFrameNumber = 0;

  /**
   * Timestamp token embedded in dumped frame filenames. Default empty.
   */
  fa::string dump_Timestamp{};

  /**
   * Base directory / name prefix for dumped frame files. Default empty.
   */
  fa::string dump_frameDumpName{};

  void REN_MaybeDumpFrame(ID3DRenderTarget* renderTarget);
} // namespace moho

/**
 * When frame dumping is armed (`dump_frameRate != 0`), decrements the positive countdown, copies the current screen
 * writer-lock surface into the supplied render target.
 */
void moho::REN_MaybeDumpFrame(
  moho::ID3DRenderTarget* const renderTarget
)
{
  if (moho::dump_frameRate == 0) {
    return;
  }

  // Positive countdown consumes one frame; a negative value dumps forever.
  if (moho::dump_frameRate > 0) {
    --moho::dump_frameRate;
  }

  moho::CD3DDevice* const device = moho::D3D_GetDevice();
  scfa::gal::Device* const device9 = device->GetGalDevice();

  // Copy the current head's screen writer-lock surface into the caller's
  // render target (whole-surface StretchRect: null source/dest rectangles).
  std::shared_ptr<moho::ID3DRenderTarget> screenLock{};
  device->GetWriterLock1(screenLock, 0);
  device->SetViewRect(screenLock.get(), renderTarget, nullptr, nullptr);

  // Accumulate the render target into the persistent dump sheet. Func10 takes
  // the previous sheet as `currentSheet` (reused/recreated as needed) and
  // returns the destination sheet, which we store back into the static lane.
  std::shared_ptr<moho::CD3DDynamicTextureSheet>& dumpSheet = RenDumpFrameSheetLane();
  moho::ID3DDeviceResources* const resources = device->GetResources();
  resources->Func10(dumpSheet, renderTarget, dumpSheet);

  // Build the numbered output path: "<name>\SCFrame_<timestamp>_<NNNNN>.bmp".
  const int frameNumber = moho::dump_outputFrameNumber++;
  const fa::string dest = scfa::STR_Printf(
    "%s\\SCFrame_%s_%05d.bmp", moho::dump_frameDumpName.c_str(), moho::dump_Timestamp.c_str(), frameNumber
  );

  // Save the accumulated sheet's texture to file. A GAL error is caught and
  // reported rather than propagated.
  if (device9 != nullptr) {
    std::shared_ptr<scfa::gal::Texture> texture{};
    dumpSheet->GetTexture(texture);
    try {
      device9->SaveTexture(texture, dest, 0, nullptr);
    } catch (const std::exception& error) {
      scfa::Warnf("Failed to save file %s: %s", dest.c_str(), error.what());
    }
  }
}
namespace moho
{
  // Console-tuning debug globals consumed by the render/debug HUD pass. All are
  // defined in the unrecovered console-vars TU; extern-declared here per the
  // established frontier pattern.
  extern bool ren_Ui;
  extern bool ren_UnitSilhouette;
  extern bool ren_ShowFrameTimes;
  extern bool ren_ShowNetworkStats;
  extern bool ren_ShowBandwidthUsage;
  extern bool UI_ShowControlUnderMouse;
  extern bool ed_EnableHook;
  extern float ren_BandwidthDisplaySeconds;
  extern float ren_BandwidthDisplayKernel;

  // ed_EnableHook gates ED_Render at the end of RenderUI;
  // RenderPreviewImage clears it while it draws.

  // Frame-driver tuning globals read by WRenViewport::D3DWindowOnDeviceRender /
  // WRenViewport::Render.
  extern bool ren_RenderNothing;
  extern bool ren_ShowWireframe;
  extern bool ren_OnlyFirstView;

  // Sound-frame sequence counter bumped once per rendered frame by the frame
  // driver. Defined in the audio TU.
  extern int snd_index;

  // Defined below, called from WRenViewport::RenderUI.
  void REN_DebugStuff(std::shared_ptr<CD3DPrimBatcher> batcher, int head);
} // namespace moho

namespace
{
  // ---- func_ren_BandwidthUsage peak-scale hysteresis state ------------------
  // Power-of-two auto-range for the bandwidth graph's Y axis. The peak scale
  // only grows immediately; it decays by half at most once per second so the
  // graph does not flicker.
  int gRenBandwidthPeakScale = 1024;
  scfa::time::Timer gRenBandwidthPeakScaleTimer; // ren_bandwidth_time1

  [[nodiscard]] int RenCeilTowardZero(
    const float x
  ) noexcept
  {
    const float truncated = std::trunc(x);
    return static_cast<int>(truncated) + (x > truncated ? 1 : 0);
  }
  [[nodiscard]] int RenFloorTowardZero(
    const float x
  ) noexcept
  {
    const float truncated = std::trunc(x);
    return static_cast<int>(truncated) - (x < truncated ? 1 : 0);
  }

  /**
   * Renders the network bandwidth-over-time debug graph for the active head: a translucent backdrop quad, five Y-axis
   * scale labels ("%5d") drawn with a 10pt Courier New font, a framed grid.
   */
  void func_ren_BandwidthUsage(
    const int graphHeightBase,            // ecx0 (== headHeight/3 at the call site)
    const int graphLeftBase,              // edx0 (== headWidth - 3*headWidth/4 - 25)
    moho::CD3DPrimBatcher* const batcher, // target of every Draw* call
    const int graphRightExtent,           // == 3*headWidth/4
    const int graphHalfHeight             // arg8 (== (headHeight - headHeight/3)/2)
  )
  {
    using moho::CD3DFont;
    using moho::CD3DBatchTexture;
    using moho::CD3DPrimBatcher;
    using moho::SBandwidthUsageSeries;
    using moho::SSendStampWindow;
    using moho::CClientManagerImpl;
    using moho::INetConnector;
    using moho::Vector3f;

    moho::ISTIDriver* const simDriver = moho::WLD_GetDriver();
    if (simDriver == nullptr) {
      return;
    }

    CClientManagerImpl* const clientMgr = simDriver->GetClientManager();

    // The graph's right edge and bottom come from its width and top coordinate.
    const int rightEdgeX = graphRightExtent + graphLeftBase;
    const int graphBottomY = graphHalfHeight + graphHeightBase;

    // Retained 10pt Courier New font handle.
    moho::CountedPtr<CD3DFont> fontHandle = CD3DFont::Create(10, "Courier New");
    CD3DFont* const font = fontHandle.tex;

    // Vertical extents from font metrics (ceil + 1).
    const int ascentCeil = RenCeilTowardZero(font->mAscent) + 1;
    const int descentCeil = RenCeilTowardZero(font->mDescent) + 1;

    // Horizontal room reserved for the "10000" labels. GetAdvance's flags
    // argument is the canonical whole-string form (-1).
    const int labelAdvanceCeil = RenCeilTowardZero(font->GetAdvance("10000", -1)) + 2;

    // ---- Color 0x80000000 --------
    {
      const std::shared_ptr<CD3DBatchTexture> whiteTex = CD3DBatchTexture::FromSolidColor(0xFFFFFFFFu);
      batcher->SetTexture(whiteTex);

      constexpr std::uint32_t kBackdropColor = 0x80000000u;
      // Corner extents.
      const float xLeft = static_cast<float>(graphRightExtent);
      const float xRight = static_cast<float>(ascentCeil);
      const float yTop = static_cast<float>(graphHalfHeight);
      const float yBottom = static_cast<float>(descentCeil);
      const CD3DPrimBatcher::Vertex topLeft{xLeft, yTop, 0.0f, kBackdropColor, 0.0f, 0.0f};
      const CD3DPrimBatcher::Vertex topRight{xLeft, yBottom, 0.0f, kBackdropColor, 0.0f, 0.0f};
      const CD3DPrimBatcher::Vertex bottomRight{xRight, yBottom, 0.0f, kBackdropColor, 0.0f, 0.0f};
      const CD3DPrimBatcher::Vertex bottomLeft{xRight, yTop, 0.0f, kBackdropColor, 0.0f, 0.0f};
      batcher->DrawQuad(topLeft, topRight, bottomRight, bottomLeft);
    }

    const int rangeSpanMs = RenFloorTowardZero(moho::ren_BandwidthDisplaySeconds * 1000.0f);
    const int windowUs = RenFloorTowardZero(moho::ren_BandwidthDisplayKernel * 1000000.0f);
    const int kernelMs = RenFloorTowardZero(moho::ren_BandwidthDisplayKernel * 1000.0f);

    // Local send-stamp window (vtable GetBetween, slot 23).
    SSendStampWindow localStamps = clientMgr->GetBetween(rangeSpanMs + kernelMs);

    // Connector send-stamp window (SnapshotSendStamps, slot 12).
    INetConnector* const connector = clientMgr->GetConnector();
    const int connectorSinceMs = rangeSpanMs + RenFloorTowardZero(moho::ren_BandwidthDisplayKernel * 1000.0f);
    SSendStampWindow connectorStamps = connector->SnapshotSendStamps(connectorSinceMs);

    // ---- Build the two smoothed byte-rate series.
    const int sampleCount = rangeSpanMs;
    const int64_t spanUs = 1000LL * static_cast<int64_t>(rangeSpanMs);

    SBandwidthUsageSeries localSeries;
    SBandwidthUsageSeries connectorSeries;

    const uint64_t localEndUs = localStamps.windowEndTimeUs;
    moho::NET_BuildBandwidthUsageSeries(
      localSeries,
      localStamps,
      sampleCount,
      localEndUs - static_cast<uint64_t>(spanUs),
      localEndUs,
      static_cast<uint64_t>(windowUs)
    );

    const uint64_t connEndUs = connectorStamps.windowEndTimeUs;
    moho::NET_BuildBandwidthUsageSeries(
      connectorSeries,
      connectorStamps,
      sampleCount,
      connEndUs - static_cast<uint64_t>(spanUs),
      connEndUs,
      static_cast<uint64_t>(windowUs)
    );

    // ---- Peak-scale auto-range (power of two). --
    int peakScale = 128;
    if (sampleCount > 0) {
      const uint32_t columns = static_cast<uint32_t>(sampleCount);
      const uint32_t nLocal = localSeries.SampleCount();
      const uint32_t nConn = connectorSeries.SampleCount();
      for (uint32_t i = 0; i < columns; ++i) {
        // Per-column max across both series' outbound+inbound rates.
        float columnMax = 0.0f;
        if (i < nConn) {
          const moho::SBandwidthUsageSample& c = connectorSeries.samples[i];
          columnMax = std::max(c.outboundBytesPerSec, c.inboundBytesPerSec);
        }
        if (i < nLocal) {
          const moho::SBandwidthUsageSample& l = localSeries.samples[i];
          columnMax = std::max(columnMax, std::max(l.outboundBytesPerSec, l.inboundBytesPerSec));
        }
        const int need = RenCeilTowardZero(columnMax);
        while (peakScale < need) {
          peakScale *= 2;
        }
      }
    }

    if (peakScale >= gRenBandwidthPeakScale) {
      gRenBandwidthPeakScaleTimer.Reset();
      gRenBandwidthPeakScale = peakScale;
    } else {
      if (gRenBandwidthPeakScaleTimer.ElapsedSeconds() >= 1.0f) {
        gRenBandwidthPeakScale >>= 1;
        gRenBandwidthPeakScaleTimer.Reset();
      }
      peakScale = gRenBandwidthPeakScale;
    }

    // Y-axis label/grid step: peakScale / 4.
    const int axisStep = peakScale >> 2;

    // Text glyph axes.
    const Vector3f textXAxis{1.0f, 0.0f, 0.0f};
    // UNRESOLVED: text yAxis lane values. Using the canonical down-screen row
    // axis from the sibling DrawNetworkStats site.
    const Vector3f textYAxis{0.0f, 1.0f, 0.0f};
    // UNRESOLVED: Render glyphScale + maxAdvance scalars. Using quiet-NaN
    // "natural size / no advance limit" to match the sibling debug-HUD Render
    // call sites.
    const float kNoGlyphScale = scfa::NaN;
    const float kNoMaxAdvance = scfa::NaN;

    // ---- Y-axis scale labels: 5 rows of "%5d". --
    {
      int labelValue = 0;         // steps by axisStep
      unsigned int rowYAccum = 0; // steps by the row-height slot y_low
      for (int row = 0; row < 5; ++row) {
        const fa::string text = scfa::STR_Printf("%5d", labelValue);
        // Baseline Y = (peakScale-derived base) - (rowYAccum >> 2), fild + the
        // MSVC unsigned->float fixup.
        const int rawY = static_cast<int>(gRenBandwidthPeakScale) - static_cast<int>(rowYAccum >> 2);
        const float labelY = static_cast<float>(static_cast<uint32_t>(rawY));
        // UNRESOLVED: label origin X lane. The origin X is threaded from the
        // same register-aliased float lane as the row index; not pinnable to
        // Render's origin.x from this frame. Anchoring at the reserved label
        // gutter (graphLeftBase - labelAdvanceCeil).
        const Vector3f origin{static_cast<float>(graphLeftBase - labelAdvanceCeil), labelY, 0.0f};
        (void)font->Render(
          text.c_str(), batcher, origin, textXAxis, textYAxis, 0xFFFFFFFFu, kNoGlyphScale, kNoMaxAdvance
        );
        labelValue += axisStep;
        rowYAccum += static_cast<unsigned int>(graphHalfHeight);
      }
    }

    // ---- Grid frame + horizontal grid lines. ----
    {
      const std::shared_ptr<CD3DBatchTexture> whiteTex = CD3DBatchTexture::FromSolidColor(0xFFFFFFFFu);
      batcher->SetTexture(whiteTex);

      // The frame-rectangle corners use the plainly derived plot bounds.
      const float rectLeftX = static_cast<float>(graphLeftBase - labelAdvanceCeil);
      const float rectRightX = static_cast<float>(rightEdgeX);
      const float rectTopY = static_cast<float>(graphHeightBase - descentCeil - ascentCeil);
      const float rectBottomY = static_cast<float>(graphHalfHeight);

      constexpr std::uint32_t kLineColor = 0xFFFFFFFFu; // eax0 == -1 on every vertex
      const auto lineVertex = [](const float x, const float y) {
        return CD3DPrimBatcher::Vertex{x, y, 0.0f, kLineColor, 0.0f, 0.0f};
      };

      // Four frame edges.
      batcher->DrawLine(lineVertex(rectLeftX, rectBottomY), lineVertex(rectLeftX, rectTopY));
      batcher->DrawLine(lineVertex(rectLeftX, rectTopY), lineVertex(rectRightX, rectTopY));
      batcher->DrawLine(lineVertex(rectRightX, rectTopY), lineVertex(rectRightX, rectBottomY));
      batcher->DrawLine(lineVertex(rectRightX, rectBottomY), lineVertex(rectLeftX, rectBottomY));

      // Right-inner vertical edge at graphBottomY-1.
      const float innerRightX = static_cast<float>(graphBottomY - 1);
      batcher->DrawLine(lineVertex(innerRightX, rectBottomY), lineVertex(innerRightX, rectTopY));

      // Five horizontal grid lines stepping down by the row-height slot.
      unsigned int gridYAccum = 0;
      for (int g = 0; g < 5; ++g) {
        const int rawY = static_cast<int>(gRenBandwidthPeakScale) - static_cast<int>(gridYAccum >> 2);
        const float gridY = static_cast<float>(static_cast<uint32_t>(rawY));
        batcher->DrawLine(lineVertex(rectLeftX, gridY), lineVertex(innerRightX, gridY));
        gridYAccum += static_cast<unsigned int>(graphHalfHeight);
      }
    }

    // ---- The two bandwidth line-pair series. ----
    // yScale = (row-height slot y_low) / peakScale. x0 colors the inbound lane,
    // x1 the outbound lane.
    const float yScale = static_cast<float>(graphHalfHeight) / static_cast<float>(peakScale);

    // xOffset = graphRightExtent + graphHeightBase, i.e. graphBottomY.
    const std::int32_t seriesXOffset = graphBottomY;

    // The line-pair yBase uses the plot bottom baseline (graphHalfHeight).
    const std::int32_t seriesYBase = graphHalfHeight;

    // Local series: inbound 0xFF0000FF, outbound 0xFFFF0000.
    moho::REN_DrawBandwidthUsageLinePair(
      *batcher,
      localSeries,
      /*xOffset=*/seriesXOffset,
      /*yBase=*/seriesYBase,
      /*yScale=*/yScale,
      /*inboundColor=*/0xFF0000FFu,
      /*outboundColor=*/0xFFFF0000u
    );

    // Connector series: inbound 0xFF8080FF, outbound 0xFFFF8080.
    moho::REN_DrawBandwidthUsageLinePair(
      *batcher,
      connectorSeries,
      /*xOffset=*/seriesXOffset,
      /*yBase=*/seriesYBase,
      /*yScale=*/yScale,
      /*inboundColor=*/0xFF8080FFu,
      /*outboundColor=*/0xFFFF8080u
    );

    // the two send-stamp views destruct here; release the retained font handle.
  }
} // namespace

/**
 * Draws the per-frame debug overlays for one head, gated by console flags: frame-time bars (ren_ShowFrameTimes), the
 * network-stats HUD (ren_ShowNetworkStats), the bandwidth graph (ren_ShowBandwidthUsage).
 */
void moho::REN_DebugStuff(
  std::shared_ptr<CD3DPrimBatcher> batcher,
  const int head
)
{
  // Added in our engine implementation (ren_GeometryDebug): the view hides the strategic icons while it is on.
  moho::geomdebug::SyncIcons();

  // Bail (releasing the batcher) when nothing is armed. Added in our engine
  // implementation (issue #322): the network panel is one more overlay.
  if (
    !moho::ren_ShowFrameTimes && !moho::ren_ShowNetworkStats && !moho::ren_ShowBandwidthUsage &&
    !moho::UI_ShowControlUnderMouse && !moho::net_ShowPanel && !moho::geomdebug::ren_GeometryDebug &&
    !moho::perfpanel::ren_PerformancePanel
  ) {
    return; // batcher shared_ptr destructs here
  }

  CD3DPrimBatcher* const primBatcher = batcher.get();

  // Select the primbatcher effect + alpha technique.
  CD3DDevice* device = moho::D3D_GetDevice();
  device->SelectFxFile("primbatcher");
  device->SelectTechnique("TAlphaBlendLinearSampleNoDepth");

  // Clear the batcher's composite-rebuild flag so the screen-space HUD
  // pass reuses the freshly set projection/view.
  primBatcher->mRebuildComposite = 0;

  const int headWidth = moho::D3D_GetDevice()->GetHeadWidth(head);
  const int headHeight = moho::D3D_GetDevice()->GetHeadHeight(head);
  const float widthF = static_cast<float>(headWidth);
  const float heightF = static_cast<float>(headHeight);

  // Screen-space orthographic projection (row-major).
  VMatrix4 projection{};
  projection.r[0] = {2.0f / widthF, 0.0f, 0.0f, 0.0f};
  projection.r[1] = {0.0f, 2.0f / (-0.0f - heightF), 0.0f, 0.0f};
  projection.r[2] = {0.0f, 0.0f, -0.5f, 0.0f};
  projection.r[3] = {(widthF / (-0.0f - widthF)) - (1.0f / widthF), (heightF / heightF) + (1.0f / heightF), 0.5f, 1.0f};
  primBatcher->SetProjectionMatrix(projection);
  primBatcher->SetViewMatrix(VMatrix4::Identity());

  // Frame-time bars over the top-left quadrant.
  if (moho::ren_ShowFrameTimes) {
    moho::TIME_RenderTimeBars(primBatcher, widthF * 0.25f, heightF * 0.25f, widthF * 0.5f, heightF * 0.5f);
  }

  if (moho::ren_ShowNetworkStats) {
    // Added in our engine implementation: only the lockstep driver has these stats; a server-mode game
    // shows its bytes by lane instead (plan WP10.10).
    if (CSimDriver* const simDriver = dynamic_cast<CSimDriver*>(moho::WLD_GetDriver())) {
      simDriver->DrawNetworkStats(primBatcher, static_cast<float>(headWidth - 25), 25.0f, 1.0f, 0.0f);
    } else {
      moho::NETPANEL_DrawServerLanes(primBatcher, static_cast<float>(headWidth - 25), 25.0f);
    }
  }

  // Bandwidth-over-time graph.
  if (moho::ren_ShowBandwidthUsage) {
    const int threeQuarterWidth = 3 * headWidth / 4;
    func_ren_BandwidthUsage(
      /*graphHeightBase=*/headHeight / 3,
      /*graphLeftBase=*/headWidth - threeQuarterWidth - 25,
      /*batcher=*/primBatcher,
      /*graphRightExtent=*/threeQuarterWidth,
      /*graphHalfHeight=*/(headHeight - headHeight / 3) / 2
    );
  }

  // Control-under-mouse debug highlight.
  if (moho::UI_ShowControlUnderMouse) {
    moho::IUIManager* const uiManager = moho::UI_GetManager();
    if (uiManager != nullptr && uiManager->HasFrames()) {
      uiManager->DebugMouseOverControl(primBatcher);
    }
  }

  // Added in our engine implementation (issue #322): the network panel, last so
  // it is on top.
  moho::NETPANEL_Draw(primBatcher, widthF, heightF);
  // Added in our engine implementation (ren_GeometryDebug): the geometry debug view's panel, under the economy bar.
  moho::geomdebug::Draw(primBatcher, 12.0f, heightF * 0.30f, std::max(1.0f, heightF / 1080.0f));
  // Added in our engine implementation (ren_PerformancePanel): between the economy and the score, on the first display.
  if (head == 0) {
    moho::perfpanel::Draw(primBatcher, widthF);
  }

  // Flush the accumulated debug geometry.
  primBatcher->Flush();
  // batcher shared_ptr destructs here.
}
namespace
{
  /// The current profile's ui_scale option, as SimDriverNetworkStats.cpp reads it;
  /// 1.0 when it is unset or not a number.
  [[nodiscard]] float BuildLabelUiScale()
  {
    moho::IUserPrefs* const prefs = moho::USER_GetPreferences();
    if (prefs == nullptr) {
      return 1.0f;
    }
    const std::lock_guard<std::recursive_mutex> lock(moho::USER_PreferencesLock()); // #247
    const LuaPlus::LuaObject value = prefs->LookupCurrentOption("ui_scale");
    if (!value.IsNumber()) {
      return 1.0f;
    }
    return std::clamp(static_cast<float>(value.GetNumber()), 0.5f, 4.0f);
  }

  /**
   * Added in our engine implementation (issue #215): scfa::diag::BuildLabel ("scfa-re, Draiget & contributors, build
   * <version or commit> <arch>") in small light text with a dark outline (so it reads on the lobby's striped bottom.
   */
  void DrawLobbyBuildLabel(
    moho::CD3DPrimBatcher* const primBatcher,
    const int head
  )
  {
    if (head != 0 || !moho::LOBBY_IsActive() || moho::WLD_GetActiveSession() != nullptr) {
      return;
    }

    const char* const label = scfa::diag::BuildLabel();
    const float uiScale = BuildLabelUiScale();
    const int fontPoints = std::max(1, static_cast<int>(std::lround(10.0f * uiScale)));
    moho::CountedPtr<moho::CD3DFont> fontHandle = moho::CD3DFont::Create(fontPoints, "Arial");
    moho::CD3DFont* const font = fontHandle.tex;
    if (font == nullptr) {
      return;
    }

    moho::CD3DDevice* const device = moho::D3D_GetDevice();
    device->SelectFxFile("primbatcher");
    device->SelectTechnique("TAlphaBlendLinearSampleNoDepth");
    primBatcher->mRebuildComposite = 0;

    // The screen-space projection REN_DebugStuff sets: pixels, origin top left.
    const float widthF = static_cast<float>(device->GetHeadWidth(head));
    const float heightF = static_cast<float>(device->GetHeadHeight(head));
    moho::VMatrix4 projection{};
    projection.r[0] = {2.0f / widthF, 0.0f, 0.0f, 0.0f};
    projection.r[1] = {0.0f, 2.0f / (-0.0f - heightF), 0.0f, 0.0f};
    projection.r[2] = {0.0f, 0.0f, -0.5f, 0.0f};
    projection.r[3] = {
      (widthF / (-0.0f - widthF)) - (1.0f / widthF), (heightF / heightF) + (1.0f / heightF), 0.5f, 1.0f
    };
    primBatcher->SetProjectionMatrix(projection);
    primBatcher->SetViewMatrix(moho::VMatrix4::Identity());

    // Baseline 4 px (scaled) above the bottom edge, below the descenders.
    const float advance = font->GetAdvance(label, -1);
    const float descent = font->mHeight - font->mAscent;
    const moho::Vector3f origin{
      std::floor((widthF - advance) * 0.5f), std::floor(heightF - descent - 4.0f * uiScale), 0.0f
    };
    const moho::Vector3f xAxis{1.0f, 0.0f, 0.0f};
    const moho::Vector3f yAxis{0.0f, -1.0f, 0.0f};
    // ARGB. The lobby's bottom bar is striped dark and light blue, so the light text gets a
    // one-pixel dark outline: drawn four times offset first, then the text over it.
    constexpr std::uint32_t kOutline = 0xE0000000u;
    constexpr std::uint32_t kText = 0xF0E6E6E6u;
    constexpr float kOffsets[4][2] = {{-1.0f, 0.0f}, {1.0f, 0.0f}, {0.0f, -1.0f}, {0.0f, 1.0f}};
    for (const auto& offset : kOffsets) {
      const moho::Vector3f shifted{origin.x + offset[0], origin.y + offset[1], 0.0f};
      (void)font->Render(label, primBatcher, shifted, xAxis, yAxis, kOutline, 0.0f, scfa::NaN);
    }
    (void)font->Render(label, primBatcher, origin, xAxis, yAxis, kText, 0.0f, scfa::NaN);

    primBatcher->Flush();
  }
} // namespace

/**
 * The UI and debug-HUD pass for the active head: binds the head's target, lets each world view's terrain draw its dirty
 * regions through the prim batcher, resets the viewport to the full head, draws the UI head when ren_Ui is set.
 */
void moho::WRenViewport::RenderUI(
  const fa::vector<SWorldViewInfo>& worldViews
)
{
  // Bind the head render target, disable secondary color write.
  CD3DDevice* const device = D3D_GetDevice();
  device->SetRenderTarget2(mHead, false, 0, 1.0f, 0);
  device->SetColorWriteState(true, false);

  CD3DPrimBatcher* const primBatcher = mPrimBatcher.get();

  // TerrainCommon slot 14 (DrawDirtyTerrain) on each view's terrain, through
  // the shared prim batcher.
  for (const SWorldViewInfo& worldView : worldViews) {
    if (TerrainCommon* const terrain = worldView.mTerrain.get(); terrain != nullptr) {
      terrain->DrawDirtyTerrain(primBatcher);
    }
  }

  // Reset the viewport to the full-screen extent, origin (0,0).
  moho::math::Vector2i viewportOrigin{0, 0};
  D3D_GetDevice()->SetViewport(&viewportOrigin, &mFullScreen, 0.0f, 1.0f);
  device->SetColorWriteState(true, false);

  // Draw the UI head when the UI is enabled.
  if (ren_Ui) {
    if (IUIManager* const uiManager = UI_GetManager()) {
      uiManager->DrawHead(mHead, primBatcher);
    }
  }

  // Debug overlays, handed a copy of the batcher.
  REN_DebugStuff(mPrimBatcher, mHead);

  // Added in our engine implementation (issue #215): the lobby's build label.
  DrawLobbyBuildLabel(primBatcher, mHead);

  // Editor render hook.
  if (ed_EnableHook) {
    ED_Render();
  }
}
namespace
{
  /**
   * Intersects one camera ray with the horizontal cartographic ground plane `y = groundY` and returns the world-space
   * hit point.
   */
  [[nodiscard]] moho::math::Vector3f IntersectCameraRayWithGroundPlane(
    const moho::GeomLine3& ray,
    const float groundY
  ) noexcept
  {
    static const moho::math::Vector3f kInvalidVec{
      platform::kPositiveNaN, platform::kPositiveNaN, platform::kPositiveNaN
    };

    if (ray.dir.y == 0.0f) {
      return kInvalidVec;
    }

    const float t = (groundY - ray.pos.y) / ray.dir.y;
    if (t < ray.closest || t > ray.farthest) {
      return kInvalidVec;
    }

    return moho::math::Vector3f{ray.pos.x + (ray.dir.x * t), ray.pos.y + (ray.dir.y * t), ray.pos.z + (ray.dir.z * t)};
  }
} // namespace

/**
 * Draws one four-line picture-in-picture frustum outline for `camera` onto the cartographic terrain, at cartographic
 * ground height `groundY`.
 */
void moho::WRenViewport::RenderCameraOutline(
  const GeomCamera3* const camera,
  const float groundY,
  const bool useFocusedColor
)
{
  if (camera == nullptr) {
    return;
  }

  CD3DPrimBatcher* const primBatcher = mPrimBatcher.get();

  primBatcher->Setup(useFocusedColor ? "TYellow" : "TRed");
  primBatcher->SetTexture(CD3DBatchTexture::FromSolidColor(0xFFFF0000u));
  primBatcher->SetProjectionMatrix(mCam->projection);
  primBatcher->SetViewMatrix(mCam->view);

  const moho::math::Vector2f kNdcCorners[4] = {
    moho::math::Vector2f{0.0f, 0.0f},
    moho::math::Vector2f{1.0f, 0.0f},
    moho::math::Vector2f{1.0f, 1.0f},
    moho::math::Vector2f{0.0f, 1.0f}
  };

  CD3DPrimBatcher::Vertex corners[4];
  for (int cornerIndex = 0; cornerIndex < 4; ++cornerIndex) {
    // The unit rectangle, so the four corner literals above ARE normalised
    // device coordinates. Going through the camera-viewport wrapper instead
    // mapped all four of them to within one pixel of the view's top-left
    // corner, collapsing the outline to a point and leaving the minimap with no
    // camera-frustum indicator.
    const GeomLine3 ray = camera->Unproject(kNdcCorners[cornerIndex], 0.0f, 1.0f, 0.0f, 1.0f);
    const moho::math::Vector3f hit = IntersectCameraRayWithGroundPlane(ray, groundY);
    corners[cornerIndex] = CD3DPrimBatcher::Vertex{hit.x, hit.y, hit.z, 0xFFFFFFFFu, 0.0f, 0.0f};
  }

  primBatcher->DrawLine(corners[0], corners[1]);
  primBatcher->DrawLine(corners[1], corners[2]);
  primBatcher->DrawLine(corners[2], corners[3]);
  primBatcher->DrawLine(corners[3], corners[0]);
  primBatcher->Flush();
}

/**
 * Only the vector's first and last element pointers are read. Renders
 * the cartographic ("strategic"/top-down) view for every world-view entry that targets `head`.
 */
unsigned int moho::WRenViewport::RenderCartographic(
  const int head,
  fa::vector<SWorldViewInfo>& worldViews
)
{
  IWldTerrainRes* const terrain = moho::REN_GetTerrainRes();
  if (terrain == nullptr) {
    return 0;
  }

  bool anyRenderable = false;
  for (const SWorldViewInfo* entry = worldViews.begin(); entry != worldViews.end(); ++entry) {
    if (!entry->mView->Func2() && entry->mView->CanShake()) {
      anyRenderable = true;
      break;
    }
  }
  if (!anyRenderable) {
    return 0;
  }

  moho::Cartographic& cartographic = terrain->GetCartographic();
  // Added in our engine implementation (water bodies): built again once the session has
  // installed the map's bodies.
  if (
    !cartographic.IsInitialized() || (terrain->mMap != nullptr && moho::CartographicWaterBodiesStale(*terrain->mMap))
  ) {
    cartographic.Initialize(terrain, 0, 0, 0, 0, 0);
  }

  scfa::gal::Device* const galInstance = scfa::gal::Device::GetInstance();
  scfa::gal::DeviceContext* const deviceContext = galInstance->GetDeviceContext();
  (void)deviceContext->GetHead(static_cast<std::uint32_t>(head));

  BoundaryRenderer* const boundaryRenderer =
    (moho::ren_PlayableBoundary && terrain->mMap != nullptr) ? &mBoundaryRenderer : nullptr;

  moho::CWldSession* const activeSession = moho::WLD_GetActiveSession();
  VisionRenderer* const visionRenderer =
    (moho::ren_FogOfWar && !moho::ren_FogOfWarHidden && activeSession != nullptr && activeSession->FocusArmy != -1)
    ? &mVisionRenderer
    : nullptr;

  unsigned int outlineDrawCount = 0;

  for (const SWorldViewInfo* entry = worldViews.begin(); entry != worldViews.end(); ++entry) {
    IRenderWorldView* const worldView = entry->mView;
    GeomCamera3* const cameraView = worldView->GetCameraView();

    if (entry->mHead != head || worldView->Func2() || !worldView->CanShake()) {
      continue;
    }

    ID3DRenderTarget::SurfaceHandle colorTarget;
    mPrimaryTargetLocks[head]->GetSurface(colorTarget);
    ID3DDepthStencil::SurfaceHandle depthStencilTarget;
    mDepthStencilLocks[head]->GetSurface(depthStencilTarget);

    cartographic.Render(
      static_cast<unsigned int>(head),
      moho::REN_GetGameTick(),
      moho::REN_GetSimDeltaSeconds(),
      worldView,
      &mRangeRenderer,
      visionRenderer,
      boundaryRenderer,
      colorTarget,
      depthStencilTarget,
      mPrimBatcher
    );

    if (!worldView->IsMiniMap()) {
      continue;
    }

    mCam = cameraView;

    D3DVIEWPORT9 restoredViewport{};
    restoredViewport.X = static_cast<DWORD>(cameraView->viewport.r[3].x);
    restoredViewport.Y = static_cast<DWORD>(cameraView->viewport.r[3].y);
    restoredViewport.Width = static_cast<DWORD>(cameraView->viewport.r[3].z);
    restoredViewport.Height = static_cast<DWORD>(cameraView->viewport.r[3].w);
    restoredViewport.MinZ = 0.0f;
    restoredViewport.MaxZ = 1.0f;
    galInstance->SetViewport(&restoredViewport);

    for (const SWorldViewInfo* other = worldViews.begin(); other != worldViews.end(); ++other) {
      if (other->mHead != head || other->mView->Func2() || other == entry) {
        continue;
      }

      const float groundY = other->mView->GetCameraOffset()->y;
      GeomCamera3* const otherCamera = other->mView->GetCameraView();
      RenderCameraOutline(otherCamera, groundY, head == 0);
      ++outlineDrawCount;
    }

    mCam = nullptr;
  }

  return outlineDrawCount;
}
namespace
{
  // ---- WRenViewport frame-driver state --------------------------------------
  bool gRenderLock = false;
  moho::StatItem* gEngineStatRenderUnitCount = nullptr;

  // Added in our engine implementation: holds `gRenderLock` for one frame. CD3DDevice::Paint drops a frame that throws;
  // a lock kept by it would make every later frame return at once, and the picture would never change again.
  struct RenderLockScope
  {
    RenderLockScope() noexcept
    {
      gRenderLock = true;
    }
    ~RenderLockScope()
    {
      gRenderLock = false;
    }
    RenderLockScope(const RenderLockScope&) = delete;
    RenderLockScope& operator=(const RenderLockScope&) = delete;
  };

  /**
   * Lazily binds the `Render_UnitCount` engine stat and atomically zeroes its
   * counter.
   */
  void ResetRenderUnitCountStat()
  {
    if (gEngineStatRenderUnitCount == nullptr) {
      if (moho::EngineStats* const stats = moho::GetEngineStats(); stats != nullptr) {
        gEngineStatRenderUnitCount = stats->GetItem2("Render_UnitCount");
        if (gEngineStatRenderUnitCount != nullptr) {
          (void)gEngineStatRenderUnitCount->Release(0);
        }
      }
    }

    if (gEngineStatRenderUnitCount == nullptr) {
      return;
    }

    gEngineStatRenderUnitCount->StorePrimaryBits(0);
  }
  // Resource parameters WRenViewport::D3DWindowOnDeviceInit builds its
  // device-dependent objects with.
  constexpr std::int32_t kViewportDebugFontPointSize = 12;
  constexpr const char* kViewportDebugFontFace = "Courier New";
  constexpr int kViewportDynamicSheetExtent = 256;
  constexpr int kViewportDynamicSheetFormat = 2;
  constexpr int kViewportHeadTargetFormat = 2;
  constexpr int kViewportHeadDepthStencilFormat = 3;
} // namespace

/**
 * Creates every device-dependent resource the viewport renders through. See the declaration for how `createBatchers`
 * splits the first-bind path from the device-rebind path.
 */
void moho::WRenViewport::D3DWindowOnDeviceInit(
  const bool createBatchers
)
{
  moho::snd_index = 0;

  if (createBatchers) {
    // `sp_counted_impl_p<CD3DTextureBatcher>` and `<CD3DPrimBatcher>` (delete the batcher); formerly unused
    // hand-written copies in CD3DTextureBatcher.cpp and CD3DPrimBatcher.cpp.
    mTexBatcher.reset(new moho::CD3DTextureBatcher());
    mPrimBatcher.reset(new moho::CD3DPrimBatcher(mTexBatcher.get()));

    mFont = moho::CD3DFont::Create(kViewportDebugFontPointSize, kViewportDebugFontFace);
  }

  mRangeRenderer.Init();
  mVisionRenderer.Init();
  mBoundaryRenderer.Init();
  // Fidelity 0: the shadow renderer starts with its settings latched but no
  // targets allocated. WRenViewport::RenderShadows re-inits it at the real
  // fidelity once it knows what the frame needs.
  (void)mShadowRenderer.Init(0);
  mSilhouetteRenderer.Init();
  moho::MeshRenderer::GetInstance()->Reset();

  moho::CD3DDevice* const device = moho::D3D_GetDevice();
  moho::ID3DDeviceResources* const resources = device->GetResources();

  if (!mDynamicTextureSheet) {
    (void)resources->NewDynamicTextureSheet(
      mDynamicTextureSheet, kViewportDynamicSheetExtent, kViewportDynamicSheetExtent, kViewportDynamicSheetFormat
    );
  }

  for (int head = 0; head < mNumHeads; ++head) {
    (void)mBloomRenderers[head].Init(head);

    if (moho::IUIManager* const uiManager = moho::UI_GetManager(); uiManager != nullptr) {
      uiManager->OnResize(head, device->GetHeadWidth(head), device->GetHeadHeight(head));
    }

    const int headWidth = device->GetHeadWidth(head);
    const int headHeight = device->GetHeadHeight(head);
    const auto headSlot = static_cast<std::size_t>(head);

    // Each slot is filled only when empty, so a device rebind restores just
    // the targets that were released rather than reallocating all of them.
    if (!mPrimaryTargetLocks[headSlot]) {
      resources->CreateRenderTarget(mPrimaryTargetLocks[headSlot], headWidth, headHeight, kViewportHeadTargetFormat);
    }
    if (!mSecondaryTargetLocks[headSlot]) {
      resources->CreateRenderTarget(mSecondaryTargetLocks[headSlot], headWidth, headHeight, kViewportHeadTargetFormat);
    }
    if (!mDepthStencilLocks[headSlot]) {
      resources->CreateDepthStencil(
        mDepthStencilLocks[headSlot], headWidth, headHeight, kViewportHeadDepthStencilFormat
      );
    }
  }
}

/**
 * Drops every device-dependent resource the viewport owns, in the exact inverse of `D3DWindowOnDeviceInit`. See the
 * declaration for how `fullShutdown` splits the device-rebind path from the app-shutdown path.
 */
void moho::WRenViewport::D3DWindowOnDeviceExit(
  const bool fullShutdown
)
{

  moho::MeshRenderer* const meshRenderer = moho::MeshRenderer::GetInstance();

  if (fullShutdown) {
    mPrimBatcher.reset();
    mTexBatcher.reset();
    mMapImager.ClearBorder();
    meshRenderer->Shutdown();

    // It drops the per-fidelity terrain statics of all three terrain TUs, three
    // groups in this order, each group being
    // `delete batcher; delete waterSurface; <sheets>.reset()`:
    //
    // Ten of the thirteen have internal linkage (the anonymous namespaces at
    // the head of HighFidelityTerrain.cpp and MediumFidelityTerrain.cpp).
    moho::REN_ReleaseTerrainSharedResources();
    moho::WaterBodySurfaces::Release();
  } else {
    meshRenderer->Reset();
  }
  ReleaseWaterBodyReflections();
  moho::water::ReleaseReflectionTargets(); // FAF: the Water Quality reflection targets are device resources too
  moho::water::ReleaseWaterReflections();  // and so is the copy of the scene depth the water reads

  mFrame.ResetTransientResources();

  if (moho::IWldTerrainRes* const terrainRes = moho::REN_GetTerrainRes(); terrainRes != nullptr) {
    terrainRes->GetCartographic().Shutdown();
    terrainRes->GetSkyDome().Reset();
  }

  mSilhouetteRenderer.mQuadVertexSheet.reset();
  mClutter.Shutdown();
  (void)mShadowRenderer.ReleaseRenderResources();
  mRangeRenderer.ResetRenderResources();

  mBoundaryRenderer.mFrame.ResetTransientResources();
  mBoundaryRenderer.mBoundaryRendererBody.ResetRenderResources();

  mVisionRenderer.ResetRenderResources();
  mThumbnailRenderer.ReleaseTargets();

  mBloomRenderers[0].ResetRenderTargets();
  mBloomRenderers[1].ResetRenderTargets();

  // Added in our engine implementation: the render scale's targets and SMAA's working targets belong to the device
  // that is going away.
  moho::REN_ReleaseRenderScale();
  moho::REN_ReleaseUiBackdrop();
  moho::SmaaRenderer::Get().Release();

  // These are the default-pool surfaces that make `IDirect3DDevice9::Reset`
  // fail if any of them outlives this call.
  mDynamicTextureSheet.reset();
  mPrimaryTargetLocks[0].reset();
  mPrimaryTargetLocks[1].reset();
  mSecondaryTargetLocks[0].reset();
  mSecondaryTargetLocks[1].reset();
  mDepthStencilLocks[0].reset();
  mDepthStencilLocks[1].reset();
  moho::GrassCover::Get().ReleaseTargets();
  moho::GroundInterface::Get().ReleaseTargets();
  moho::HiddenUnits::Get().ReleaseTargets();
}

/**
 * Drives one engine frame. Resets the per-frame unit stat and every render counter, ticks each registered world view's
 * terrain, advances the global mesh frame counter/interpolant, then runs `Render` once per configured head.
 */
void moho::WRenViewport::D3DWindowOnDeviceRender()
{
  SCFA_PROFILE_ZONE_NAMED("Render");
  moho::CTimeBarSection renderSection("Render");
  if (gRenderLock) {
    return;
  }
  const scfa::gal::RenderProfileScope profileFrame("Frame"); // FAF instrumentation (scfa/gal/RenderProfiler.h)
  moho::perfpanel::Sync(); // Added in our engine implementation (ren_PerformancePanel)
  const scfa::gal::WholeFrameScope wholeFrame;
  const RenderLockScope renderLock{};
  // What a dropped frame's world view left: its camera, and a temporal frame still waiting for its resolve.
  mCam = nullptr;
  moho::TemporalAA::Get().EndView();

  ResetRenderUnitCountStat();
  (void)moho::D3D_GetDevice()->InitRenderEngineStats();
  moho::D3D_GetDevice()->PublishDrawStatistics();

  // Dynamic Lights switched on after the effects were built without the light pass: rebuild them now, before anything
  // of this frame is drawn. The terrain renderers set the water and terrain variables once, when they are made: the new
  // effects have lost them, so they are made again.
  // The same for the terrain effect of a map with water bodies (the water level patch, TerrainWaterLevels.h), and for
  // the water effect when the ocean or the wave simulation is switched (its terrain makes the water surface again).
  // The particle effect is patched only while the soft particles, a forced faint-texel discard or the
  // large-particle quality are on: built again when that changes (its variables find the new effect by name).
  (void)moho::particlelowres::ApplyLive();
  const bool lightsRebuilt = moho::lights::ApplyLiveLevel();
  (void)moho::lights::ApplyPropsGgxLive(); // mesh.fx with or without the props material patch (#512)
  (void)moho::lights::ApplyWreckGlowLive();
  (void)moho::meshbones::ApplyLive(); // mesh.fx with or without the bone palette texture (ren_MeshBoneTexture)
  // mesh.fx and terrain.fx with or without the modern lighting (ren_ModernLighting)
  const bool modernRebuilt = moho::lighting::ApplyModernLightingLive();
  // terrain.fx with or without the decal early-out (ren_DecalEarlyOut)
  const bool decalRebuilt = moho::terrain::ApplyDecalEarlyOutLive();
  // terrain.fx with its tessellated techniques (ren_TerrainTessellation)
  const bool reliefRebuilt = moho::TERRAIN_ApplyTessellationLive();
  const bool terrainEffectRebuilt =
    moho::water::ApplyTerrainWaterLevelsLive() || modernRebuilt || decalRebuilt || reliefRebuilt;
  const bool simEffectRebuilt = moho::water::ApplySimPatchLive();
  const bool waterEffectRebuilt = moho::water::ApplyOceanLive() || simEffectRebuilt;
  if (terrainEffectRebuilt || waterEffectRebuilt || lightsRebuilt) {
    for (SWorldViewInfo& worldView : mWorldViews) {
      if (worldView.mTerrain && moho::REN_GetTerrainRes() != nullptr) {
        worldView.mTerrain.reset(IRenTerrain::Create());
        if (worldView.mTerrain) {
          (void)worldView.mTerrain->Create(REN_GetTerrainRes());
        }
      }
    }
  }

  for (SWorldViewInfo& worldView : mWorldViews) {
    worldView.mView->Func1();
  }

  // ++sFrameCounter; sCurrentInterpolant = REN_GetSimDeltaSeconds(); the helper
  // is byte-identical.
  moho::MeshInstance::SetCurrentInterpolant();
  moho::water::BeginWaterFrame(); // FAF: the water's feeds and step run once a frame (WaterSimulation.h)
  // Added in our engine implementation: this frame's hour, light, weather, fog and exposure (Environment.h).
  moho::Environment::Get().BeginFrame();

  // Added in our engine implementation (moho::gViewportOnlyView): only that view drawn, the others kept
  // registered (the map editor's own view in front of a play's session).
  fa::vector<SWorldViewInfo> onlyView{};
  if (moho::gViewportOnlyView != nullptr) {
    for (const SWorldViewInfo& worldView : mWorldViews) {
      if (worldView.mView == moho::gViewportOnlyView) {
        onlyView.push_back(worldView);
      }
    }
  }

  for (int head = 0; head < mNumHeads; ++head) {
    if (!onlyView.empty()) {
      Render(head, onlyView);
    } else if (moho::ren_OnlyFirstView && !mWorldViews.empty()) {
      // Debug mode: render only the first registered world view.
      fa::vector<SWorldViewInfo> firstViewOnly{};
      firstViewOnly.push_back(mWorldViews.front());
      Render(head, firstViewOnly);
    } else {
      Render(head, mWorldViews);
    }
  }

  ++moho::snd_index;
}

/**
 * Renders one top-down "strategic map" snapshot of the active world into this viewport's retained 256x256 preview
 * texture (the sheet `GetPreviewImage()` returns, allocated once by `D3DWindowOnDeviceInit` via.
 */
void moho::WRenViewport::RenderPreviewImage(
  [[maybe_unused]] const bool forceRegenerate
)
{
  moho::ed_EnableHook = false;

  moho::CD3DDevice* const device = moho::D3D_GetDevice();
  const int headWidth = device->GetHeadWidth(0);
  const int headHeight = device->GetHeadHeight(0);

  // REN_GetTerrainRes folds in the same session/map null check this file
  // already substitutes for that exact expression elsewhere (see
  // WRenViewport::D3DWindowOnDeviceExit); the extra null guard below only
  // matters if this is ever reached without a loaded world, which does not
  // happen on any real call path.
  moho::IWldTerrainRes* const terrainRes = moho::REN_GetTerrainRes();
  if (terrainRes == nullptr) {
    moho::ed_EnableHook = true;
    return;
  }
  moho::STIMap* const map = terrainRes->mMap;

  moho::RCamManager* const camManager = moho::CAM_GetManager();
  moho::CameraImpl* const camera = camManager->CreateCamera("Strategic map render camera", *map, nullptr);
  camera->CameraSetViewport(moho::math::Vector2f(0.0f, 0.0f), moho::math::Vector2f(256.0f, 256.0f));

  const moho::math::AxisAlignedBox3f mapBounds = map->GetBounds3D();
  float mapExtent = mapBounds.Max.x - mapBounds.Min.x;
  if ((mapBounds.Max.z - mapBounds.Min.z) > mapExtent) {
    mapExtent = mapBounds.Max.z - mapBounds.Min.z;
  }
  const moho::math::Vector3f mapCenter{
    (mapBounds.Min.x + mapBounds.Max.x) * 0.5f,
    (mapBounds.Max.y + mapBounds.Min.y) * 0.5f,
    (mapBounds.Min.z + mapBounds.Max.z) * 0.5f
  };
  camera->TargetManual(mapCenter, 3.1415925f, 1.5707963f, mapExtent, 0.0f);

  camManager->Frame(0.0f, 0.0f);

  const bool savedUi = moho::ren_Ui;
  const bool savedFx = moho::ren_Fx;
  const bool savedWorldBorder = moho::ren_WorldBorder;
  const bool savedDistanceFog = moho::fog_DistanceFog;
  const bool savedSelect = moho::ren_Select;
  const bool savedShadows = moho::ren_Shadows;
  const bool savedFog = moho::ren_fog;

  moho::ren_Shadows = false;
  moho::fog_DistanceFog = false;
  moho::ren_fog = false;
  moho::ren_Select = false;
  moho::ren_Fx = false;
  moho::ren_WorldBorder = false;
  moho::ren_Ui = false;

  moho::SimpleRenderWorldView previewView(const_cast<moho::GeomCamera3*>(&camera->CameraGetView()));

  SWorldViewInfo worldViewEntry{};
  worldViewEntry.mView = &previewView;
  worldViewEntry.mTerrain.reset(moho::IRenTerrain::Create());
  if (worldViewEntry.mTerrain) {
    (void)worldViewEntry.mTerrain->Create(terrainRes);
  }

  fa::vector<SWorldViewInfo> previewWorldViews{};
  previewWorldViews.push_back(worldViewEntry);
  // Added in our engine implementation (ren_Taa): a preview is a one-off picture, not the next frame
  // of the game's view.
  moho::TemporalAA::Get().SetPreviewRender(true);
  Render(0, previewWorldViews);
  moho::TemporalAA::Get().SetPreviewRender(false);

  moho::ren_Ui = savedUi;
  moho::ren_WorldBorder = savedWorldBorder;
  moho::ren_Fx = savedFx;
  moho::ren_Select = savedSelect;
  moho::fog_DistanceFog = savedDistanceFog;
  moho::ren_fog = savedFog;
  moho::ren_Shadows = savedShadows;

  device->SetRenderTarget2(0, false, 0, 1.0f, 0);
  device->SetColorWriteState(false, true);

  mFrame.mName = "TOpaque";
  mFrame.InitTransformedVerts(static_cast<float>(headWidth), static_cast<float>(headHeight));
  mFrame.SetTexture(0, mPrimaryTargetLocks[0]);
  mFrame.Render(headWidth, headHeight);

  std::shared_ptr<moho::ID3DRenderTarget> screenLock{};
  device->GetWriterLock1(screenLock, 0);
  device->SetViewRect(screenLock.get(), mPrimaryTargetLocks[0].get(), nullptr, nullptr);

  moho::ID3DDeviceResources* const resources = device->GetResources();
  std::shared_ptr<moho::CD3DDynamicTextureSheet> previewSheet{};
  resources->Func10(previewSheet, mPrimaryTargetLocks[0].get(), moho::ID3DDeviceResources::DynamicTextureSheetHandle{});
  moho::CD3DDynamicTextureSheet* const resolvedSheet = previewSheet.get();

  const RECT sourceRect{0, 0, 256, 256};
  const std::shared_ptr<moho::ID3DTextureSheet> previewImage = GetPreviewImage();
  device->UpdateSurface(resolvedSheet, previewImage.get(), &sourceRect, nullptr);

  moho::ed_EnableHook = true;

  // Forgets itself from RCamManager::mCams as part of ~CameraImpl chaining
  // into ~RCamCamera (see CameraImpl.h); no ForgetCamera call is needed here.
  delete camera;
}
namespace
{
  // TEMPORARY BISECT SWITCH -- delete once the commander-spawn heap corruption is attributed.
  [[nodiscard]] bool ShadowsDisabledByEnv() noexcept
  {
    static const bool disabled = [] {
      std::size_t length = 0u;
      char value[8] = {};
      return ::getenv_s(&length, value, sizeof(value), SCFA_ENV("NO_SHADOWS")) == 0 && length != 0u && value[0] == '1';
    }();
    // Runtime toggle: "<SCFA_TOGGLE_DIR>\noshadow.on" while it exists.
    static char sToggleDir[512] = {};
    static bool sToggleDirResolved = false;
    if (!sToggleDirResolved) {
      sToggleDirResolved = true;
      std::size_t length = 0u;
      if (::getenv_s(&length, sToggleDir, sizeof(sToggleDir), SCFA_ENV("TOGGLE_DIR")) != 0 || length == 0u) {
        sToggleDir[0] = 0;
      }
    }
    static unsigned sPollCounter = 0u;
    static bool sToggled = false;
    if (sToggleDir[0] != 0 && (sPollCounter++ % 30u) == 0u) {
      char path[640];
      (void)std::snprintf(path, sizeof(path), "%s\\noshadow.on", sToggleDir);
      sToggled = ::GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
    }
    return disabled || sToggled;
  }

  [[nodiscard]] bool RenderAdditionsDisabled() noexcept
  {
    static const bool disabled = [] {
      std::size_t length = 0u;
      char value[8] = {};
      return ::getenv_s(&length, value, sizeof(value), SCFA_ENV("NO_RENDER_ADDITIONS")) == 0 && length != 0u &&
        value[0] == '1';
    }();
    return disabled;
  }

  // Added in our engine implementation (render scale): the scaled frame's state while the world loop runs (render
  // thread only). UpdateRenderViewportCoordinates reads it to hand the world pass the scaled view rectangle; null
  // whenever the world is drawn at the window's size.
  moho::ScaledWorldFrame* sActiveScaledWorld = nullptr;

  // The scope of the frame being drawn, for RenderWorldView, which runs once per view inside the loop of Render.
  class ScaledWorldScope;
  ScaledWorldScope* sScaledWorldScope = nullptr;

  // A view is skipped when its slot-9 query answers true, when slot 12 does (so
  // every minimap is left to the cartographic pass and never gets the 3D
  // world/fog pass), when it belongs to another head, and, under
  // `ren_HideSecondary`, when it is not the first view.
  [[nodiscard]] bool DrawsWorldOn(
    const moho::SWorldViewInfo& worldView,
    const int head,
    const moho::SWorldViewInfo* const begin
  )
  {
    return worldView.mView != nullptr && !worldView.mView->Func2() && !worldView.mView->CanShake() &&
      worldView.mHead == head && !(moho::ren_HideSecondary && &worldView != begin);
  }

  // Scaled drawing of the world loop: begins when the level asks for it, always puts the engine's lanes back, even when
  // the loop throws.
  class ScaledWorldScope
  {
  public:
    // `hasWorld`: a head without a 3D view needs no smaller targets.
    ScaledWorldScope(
      const bool hasWorld,
      moho::CD3DDevice& device,
      const int head,
      std::shared_ptr<moho::CD3DRenderTarget>& primary,
      std::shared_ptr<moho::CD3DRenderTarget>& secondary,
      std::shared_ptr<moho::CD3DDepthStencil>& viewportDepth
    )
      : mDevice(device)
      , mPrimary(primary)
      , mSecondary(secondary)
      , mViewportDepth(viewportDepth)
    {
      if (hasWorld && moho::REN_BeginScaledWorld(mFrame, device, head, primary, secondary, viewportDepth)) {
        sActiveScaledWorld = &mFrame;
      }
      sScaledWorldScope = this;
    }
    ScaledWorldScope(const ScaledWorldScope&) = delete;
    ScaledWorldScope& operator=(const ScaledWorldScope&) = delete;
    ~ScaledWorldScope()
    {
      End();
      sScaledWorldScope = nullptr;
    }

    // The world part of a view is drawn: native lanes back, then the view is upscaled into the back buffer.
    bool Suspend(
      scfa::gal::Device* const galDevice
    )
    {
      if (!mFrame.active || !mFrame.swapped) {
        return false;
      }
      End();
      if (galDevice != nullptr) {
        // The post effects sharpen the upscaled view (ren_Sharpen), so the upscale does not sharpen it a second time.
        const bool postSharpens = !RenderAdditionsDisabled() && moho::ren_Sharpen > 0.0f;
        moho::REN_ResolveScaledWorld(mFrame, *galDevice, postSharpens ? 0.0f : moho::ren_RenderScaleSharpness);
      }
      return true;
    }

    [[nodiscard]] bool UsesFastScale() const noexcept
    {
      return mFrame.fast;
    }

    // The next view of the frame: the scaled targets again (not cleared).
    void Resume()
    {
      if (mFrame.active && !mFrame.swapped) {
        moho::REN_ResumeScaledWorld(mFrame, mDevice, mPrimary, mSecondary, mViewportDepth);
        sActiveScaledWorld = &mFrame;
      }
    }

    // The world loop is done.
    void Finish(
      scfa::gal::Device* const galDevice
    )
    {
      (void)Suspend(galDevice);
      mFrame.active = false;
    }

  private:
    void End()
    {
      if (sActiveScaledWorld == &mFrame) {
        sActiveScaledWorld = nullptr;
      }
      moho::REN_EndScaledWorld(mFrame, mDevice, mPrimary, mSecondary, mViewportDepth);
    }

    moho::CD3DDevice& mDevice;
    std::shared_ptr<moho::CD3DRenderTarget>& mPrimary;
    std::shared_ptr<moho::CD3DRenderTarget>& mSecondary;
    std::shared_ptr<moho::CD3DDepthStencil>& mViewportDepth;
    moho::ScaledWorldFrame mFrame;
  };
} // namespace

/**
 * Added in our engine implementation: one world view of `Render`'s per-view
 * loop. A view it skips returns.
 */
/**
 * Added in our engine implementation (ren_Fxaa, ren_Sharpen, ren_Grade): anti-aliasing, sharpening and grading for a
 * world view on Direct3D 11, 12 and Vulkan, which have no multisampled back buffer.
 */
void moho::WRenViewport::RenderWorldViewPostEffects(
  const bool inFrameCopy
)
{
  if (!mPrimaryTargetLocks[mHead] || RenderAdditionsDisabled()) {
    return;
  }
  moho::CD3DDevice* const device = moho::D3D_GetDevice();
  // Added in our engine implementation (ren_RenderScale): the world may have been drawn into a smaller area; the
  // post passes cover the whole view.
  if (moho::TemporalAA& taa = moho::TemporalAA::Get(); taa.Pending()) {
    const int* const full = taa.FullRect();
    moho::math::Vector2i fullPos{full[0], full[1]};
    moho::math::Vector2i fullSize{full[2], full[3]};
    device->SetViewport(&fullPos, &fullSize, 0.0f, 1.0f);
  }
  bool copied = inFrameCopy; // the frame copy holds the picture already
  const auto overHeadCopy = [&](const char* const profileName, auto&& render) {
    const scfa::gal::RenderProfileScope profile(profileName);
    moho::math::Vector2i viewPos{};
    moho::math::Vector2i viewSize{};
    float viewMinZ = 0.0f;
    float viewMaxZ = 1.0f;
    device->GetView(&viewPos, &viewSize, &viewMinZ, &viewMaxZ);
    std::shared_ptr<moho::ID3DRenderTarget> headTarget{};
    device->GetWriterLock1(headTarget, mHead);
    if (!copied) {
      const scfa::gal::RenderProfileScope profileCopy("PostCopy"); // render profile: the head copied for the pass
      device->SetViewRect(headTarget.get(), mPrimaryTargetLocks[mHead].get(), nullptr, nullptr);
    }
    copied = false;
    moho::ID3DRenderTarget::SurfaceHandle copy{};
    (void)mPrimaryTargetLocks[mHead]->GetSurface(copy);
    if (!copy) {
      return;
    }
    // The passes read pixel positions of the whole head (SV_Position over the head's size) and
    // write only inside the view.
    device->SetViewport(&viewPos, &viewSize, viewMinZ, viewMaxZ);
    render(
      *copy,
      device->GetHeadWidth(static_cast<unsigned int>(mHead)),
      device->GetHeadHeight(static_cast<unsigned int>(mHead))
    );
    device->SetViewport(&viewPos, &viewSize, viewMinZ, viewMaxZ);
  };
  // Added in our engine implementation (ren_Taa): temporal anti-aliasing replaces
  // FXAA while it runs.
  bool temporal = false;
  // Added in our engine implementation (ren_OutputDirect): its result goes back into the frame copy, which sharpening
  // and grading then read.
  bool direct = false;
  int directView[4]{};
  if (moho::TemporalAA& taa = moho::TemporalAA::Get(); taa.Pending()) {
    const bool takesDirect = moho::PostRenderer::Get().TakesDirect();
    overHeadCopy("Taa", [&](scfa::gal::RenderTarget& copy, const int, const int) {
      moho::math::Vector2i viewPos{};
      moho::math::Vector2i viewSize{};
      float viewMinZ = 0.0f;
      float viewMaxZ = 1.0f;
      device->GetView(&viewPos, &viewSize, &viewMinZ, &viewMaxZ);
      temporal = taa.Resolve(copy, viewPos.x, viewPos.y, viewSize.x, viewSize.y, !takesDirect);
      direct = temporal && takesDirect;
      if (direct) {
        {
          const moho::HeadTargetSwap copyInHead(device->mRenderTargetLocks[mHead], mPrimaryTargetLocks[mHead]);
          device->SetRenderTarget2(mHead, false, 0, 1.0f, 0);
          device->SetViewport(&viewPos, &viewSize, viewMinZ, viewMaxZ);
          taa.DrawResult(viewPos.x, viewPos.y, viewSize.x, viewSize.y);
        }
        device->SetRenderTarget2(mHead, false, 0, 1.0f, 0);
      }
      directView[0] = viewPos.x;
      directView[1] = viewPos.y;
      directView[2] = viewSize.x;
      directView[3] = viewSize.y;
    });
  }
  if (inFrameCopy && !temporal) {
    // No history to blend with after all: the picture goes into the head as it is, for the passes below.
    moho::math::Vector2i viewPos{};
    moho::math::Vector2i viewSize{};
    float viewMinZ = 0.0f;
    float viewMaxZ = 1.0f;
    device->GetView(&viewPos, &viewSize, &viewMinZ, &viewMaxZ);
    std::shared_ptr<moho::ID3DRenderTarget> headTarget{};
    device->GetWriterLock1(headTarget, mHead);
    const RECT view{viewPos.x, viewPos.y, viewPos.x + viewSize.x, viewPos.y + viewSize.y};
    device->SetViewRect(mPrimaryTargetLocks[mHead].get(), headTarget.get(), &view, &view);
    device->SetRenderTarget2(mHead, false, 0, 1.0f, 0);
    device->SetViewport(&viewPos, &viewSize, viewMinZ, viewMaxZ);
  }
  if (moho::FxaaRenderer& fxaa = moho::FxaaRenderer::Get(); !temporal && fxaa.IsActive()) {
    overHeadCopy("Fxaa", [&](scfa::gal::RenderTarget& copy, const int width, const int height) {
      fxaa.Render(copy, width, height);
    });
  } else if (moho::SmaaRenderer& smaa = moho::SmaaRenderer::Get(); !temporal && smaa.IsActive()) {
    overHeadCopy("Smaa", [&](scfa::gal::RenderTarget& copy, const int width, const int height) {
      smaa.Render(copy, width, height);
    });
  }
  if (moho::PostRenderer& post = moho::PostRenderer::Get(); direct) {
    copied = true;
    overHeadCopy("Post", [&](scfa::gal::RenderTarget& copy, const int width, const int height) {
      post.RenderDirect(copy, directView, width, height);
    });
  } else if (post.IsActive()) {
    overHeadCopy("Post", [&](scfa::gal::RenderTarget& copy, const int width, const int height) {
      post.Render(copy, width, height);
    });
  }
}

void moho::WRenViewport::RenderWorldView(
  SWorldViewInfo* const worldView,
  const int head,
  const SWorldViewInfo* const begin,
  const bool regenerateShoreline
)
{
  if (!DrawsWorldOn(*worldView, head, begin)) {
    return;
  }

  // `IRenderWorldView::GetCamera()` returns a `CameraImpl*` (see
  // IRenderWorldView.h slot 3) - a whole camera-control object, not the
  // embedded GeomCamera3 transform/projection state itself. The prior
  // reinterpret_cast straight to `GeomCamera3*` treated CameraImpl's own
  // layout (RCamCamera broadcaster fields, the CScriptEvent sub-object,
  // mName, mTerrainMap, ...) as if it were GeomCamera3, so every read
  // through `mCam` below (view/projection matrices, transform) pulled
  // unrelated CameraImpl bytes instead - confirmed live via dbgrun: the
  // resulting "position" was nonsense (~31219 on two axes) even though
  // CameraImpl's own CameraGetView()/UpdateCoords() computed a perfectly
  // sane transform. CameraGetView() is the real, correctly-offset
  // accessor for the embedded GeomCamera3 (CameraImpl.cpp:2007-2010:
  // `return As(this)->mCam;`).
  //
  // For `CUIWorldView` that is the same `&mCamera->CameraGetView()`; a `SimpleRenderWorldView` (the
  // strategic preview render, the map editor's view) has a view but no `CameraImpl`, and is drawn.
  mCam = worldView->mView->GetCameraView();
  if (mCam == nullptr) {
    return;
  }
  gWorldDrawnThisFrame = true;
  // Added in our engine implementation (ren_Taa): the world passes of the first view draw with the camera
  // moved by this frame's sub-pixel offset; the view's overlay below draws with the unmoved one.
  moho::GeomCamera3* const unjitteredCamera = mCam;
  if (
    moho::TemporalAA& taa = moho::TemporalAA::Get();
    worldView == begin && !RenderAdditionsDisabled() && !taa.PreviewRender() && taa.IsActive()
  ) {
    moho::CD3DDevice* const device = moho::D3D_GetDevice();
    mCam = taa.Jitter(
      *mCam,
      static_cast<bool>(mPrimaryTargetLocks[mHead]),
      device->GetHeadWidth(static_cast<unsigned int>(mHead)),
      device->GetHeadHeight(static_cast<unsigned int>(mHead))
    );
  }
  // Added in our engine implementation (ren_GeometryDebug): the camera the ground's mesh is made for.
  const moho::GeomCamera3* const groundMeshCamera = mCam;

  // Added in our engine implementation (ren_Hdr, #511): the first view's world passes draw into a floating-point
  // frame, mapped into the head just before the post passes (EndView below); the scope puts the head back on any
  // other way out, also when a pass throws.
  //
  // Added in our engine implementation (render scale): the head's target slots already hold the scaled world's smaller
  // targets, so the float frame is made their size, and the tone map runs into the scaled colour target before the
  // scaled view is upscaled into the head.
  const bool worldDrawnScaled = sActiveScaledWorld != nullptr && sActiveScaledWorld->active;
  const moho::HdrRenderer::ViewScope hdrScope{};
  if (worldView == begin && !RenderAdditionsDisabled() && !moho::TemporalAA::Get().PreviewRender()) {
    (void)moho::HdrRenderer::Get().BeginView(
      mHead,
      mPrimaryTargetLocks[mHead],
      worldDrawnScaled ? sActiveScaledWorld->width : 0,
      worldDrawnScaled ? sActiveScaledWorld->height : 0
    );
  }

  // Ground clutter, refreshed once per frame off the primary world view.
  // `UpdateCurrent` retires regions the camera has left, `GenerateNew` fills in
  // the ones it has entered; both take the view camera and live on the viewport.
  // TEMPORARY: SCFA_NO_CLUTTER=1 skips only this block (black-sliver triage).
  static const bool sClutterDisabled = [] {
    std::size_t length = 0u;
    char value[8] = {};
    return ::getenv_s(&length, value, sizeof(value), SCFA_ENV("NO_CLUTTER")) == 0 && length != 0u && value[0] == '1';
  }();
  if (moho::ren_Clutter && worldView == begin && !RenderAdditionsDisabled() && !sClutterDisabled) {
    mClutter.UpdateCurrent(mCam);
    mClutter.GenerateNew(mCam);
  }

  // This is what makes graphics_Fidelity, which the Options screen changes
  // live, take effect in a running game: starting on Low and choosing High left
  // the Low terrain and water in place without it.
  if (worldView->mTerrain && !worldView->mTerrain->IsFidelity(moho::graphics_Fidelity)) {
    worldView->mTerrain.reset(IRenTerrain::Create());
    if (worldView->mTerrain) {
      (void)worldView->mTerrain->Create(REN_GetTerrainRes());
    }
  }

  // Refresh mScreenPos/mScreenSize/mFullScreen from THIS view's camera before drawing it.
  //
  // Added in our engine implementation (render scale): with a level below 100 % the world of this view is drawn into
  // the scaled targets (the scope swaps the head's lanes in Render), and the rectangle read below is the scaled one.
  if (sScaledWorldScope != nullptr) {
    sScaledWorldScope->Resume();
  }
  UpdateRenderViewportCoordinates();

  // Render the atmosphere/cloud sky dome for this world view before the terrain
  // composite pass (guarded by the ren_SkyDome tuning flag).
  if (moho::ren_SkyDome) {
    const scfa::gal::RenderProfileScope profileSky("SkyDome");
    RenderSkyDome();
  }

  // Modern lighting: this frame's strengths, and whether the HDR pass applies the curve
  // (docs/graphics/MODERN_LIGHTING.md).
  moho::lighting::BindModernLightingFrame();
  // Dynamic lights on the ground: their strength and the white their room ends at (docs/graphics/DYNAMIC_LIGHTS.md).
  const bool hdrCurve = moho::HdrRenderer::Get().InView() && moho::ren_HdrCurve != 0;
  moho::lights::BindGround(hdrCurve);
  // Beams, explosions and shields over ground that is bright already (EffectCover.h).
  moho::effectcover::BindView(hdrCurve);

  moho::TerrainCommon* const terrain = worldView->mTerrain.get();

  // ren_Terrain off (map scripts that draw their ground as meshes) still runs this block: the terrain's draws skip
  // themselves, while the render context keeps the camera the water passes below read, and the meshes keep shadows.
  if (terrain != nullptr) {
    // Per-frame render-context update (TerrainCommon slot 5). The viewport block is the 3 contiguous Vector2i fields
    // (mScreenPos/mScreenSize/mFullScreen). minimapPass is always false from this call site; forceRegenerate
    // is the `ren_RegenShore` latch taken on entry. Passing 1 here rebuilt the whole shoreline every frame.
    {
      const scfa::gal::RenderProfileScope profileTerrainContext("TerrainContext");
      terrain->UpdateRenderContext(
        moho::REN_GetGameTick(),
        moho::REN_GetSimDeltaSeconds(),
        mCam,
        reinterpret_cast<const std::int32_t*>(&mScreenPos),
        false,
        regenerateShoreline ? 1 : 0
      );
    }

    {
      const scfa::gal::RenderProfileScope profileTerrainNormals("TerrainNormals");
      RenderTerrainNormals(terrain);
      const scfa::gal::RenderProfileScope profileBasis("TNormalsBasis"); // render profile: TCreateBasis
      TransformTerrainNormals();
    }

    // The shadow pass, between the normal transform and the composite.
    {
      const scfa::gal::RenderProfileScope profileShadows("Shadows");
      // ren_Taa: the shadow map is fitted to the unmoved camera, so its texels don't move with the offset.
      mShadowRenderer.RenderFrameShadows(terrain, *unjitteredCamera, worldView->mView->CameraGetTargetZoom());
    }

    // The sun's shadow camera for the light field: the shaders rebuild a pixel's world position from its shadow
    // coordinates (docs/graphics/LIGHTING_V2.md).
    moho::lights::SetSunShadowCamera(mShadowRenderer.mCamera.inverseViewProjection, mShadowRenderer.mShadowCameraValid);

    // Dynamic lights: evaluate the pool for this frame before anything is lit (docs/graphics/DYNAMIC_LIGHTS.md).
    {
      const scfa::gal::RenderProfileScope profileLights("LightsFrame"); // render profile: the lights of the frame
      moho::lights::BeginFrame(moho::REN_GetGameTick(), moho::REN_GetSimDeltaSeconds());
      // ren_Taa: the light field's window is fitted to the unmoved camera, as the shadow map is; the offset moved a
      // corner's ray across the horizon and back, and the window changed size with it every frame.
      moho::lights::SetView(*unjitteredCamera);
    }

    FogOn(worldView->mView->CameraGetZoom());
    if (moho::ren_TerrainSurface) {
      const scfa::gal::RenderProfileScope profileTerrain("Terrain");
      RenderCompositeTerrain(terrain);
    }
  }

  // Range-ring pass for the normal (non-cartographic) world view, between the
  // terrain composite and the mesh batch.
  //
  // Without this the range renderer only ever ran from `Cartographic::Render`,
  // so every range overlay - build range, weapon ranges, intel - was visible in
  // the minimap and in cartographic mode but never in the ordinary 3D view.
  // FAF's patch calls its replacement of `RangeRenderer::Render` here; ours
  // already covers all of that, so it is called directly.
  moho::CWldSession* const rangeSession = moho::WLD_GetActiveSession();
  moho::CameraImpl* const rangeCamera = worldView->mView->GetCamera();
  const bool drawRanges = rangeSession != nullptr && rangeCamera != nullptr && moho::ren_Ranges && moho::ren_Ui &&
    mRangeRenderer.GatherInView(
      rangeSession, rangeCamera, static_cast<unsigned int>(head), moho::REN_GetSimDeltaSeconds()
    );
  moho::Weather& weather = moho::Weather::Get();
  const bool weatherActive = terrain != nullptr && weather.IsActive();
  // Added in our engine implementation (ren_GroundInterface): with a pass on that draws over the ground, the rings
  // wait until all of them are done.
  moho::GroundInterface& ground = moho::GroundInterface::Get();
  const bool groundActive = terrain != nullptr && moho::ren_Terrain && mPrimaryTargetLocks[mHead] && ground.IsActive();
  const bool grassActive = groundActive && moho::GrassCover::Get().IsActive();
  ground.BeginView(mHead, mScreenPos.x, mScreenPos.y, mScreenSize.x, mScreenSize.y);
  const std::int32_t worldSize[2] = {mScreenSize.x, mScreenSize.y};
  const bool rangesLate = groundActive && drawRanges &&
    (grassActive || weatherActive || moho::AmbientOcclusionRenderer::Get().IsActive() ||
     moho::BounceLight::Get().IsActive() || moho::SkySim::Get().HasCloudShadows()) &&
    ground.KeepTerrain();
  const moho::RangeFieldView rangeView{mCam, mScreenPos.x, mScreenPos.y, mScreenSize.x, mScreenSize.y};
  if (drawRanges && !rangesLate) {
    const scfa::gal::RenderProfileScope profileRanges("Ranges");
    // Added in our engine implementation (ren_Hdr): the rings keep the 8-bit picture's
    // colours (HdrRenderer).
    moho::HdrRenderer::Get().BeginInterface();
    mRangeRenderer.RenderInView(
      rangeSession, rangeCamera, static_cast<unsigned int>(head), moho::REN_GetSimDeltaSeconds(), rangeView
    );
    moho::HdrRenderer::Get().EndInterface();
  }

  // Rebuild the global mesh-renderer batch map for this frame/view before the
  // mesh draw passes below. The Vector4f fade-plane argument is the second row
  // of the camera viewport matrix (`viewport.r[1]`).
  moho::MeshRenderer* const meshRenderer = moho::MeshRenderer::GetInstance();
  {
    const scfa::gal::RenderProfileScope profileMeshBatch("MeshBatch");
    meshRenderer->Batch(
      moho::REN_GetGameTick(),
      moho::REN_GetSimDeltaSeconds(),
      *mCam,
      mCam->viewport.r[1],
      moho::MeshAutoLodPixels(*mCam)
    );
  }
  // A frame without a shadow map builds the ray-traced scene from this batch (ren_RayViewBatch).
  moho::RayScene::Instance().SubmitFromViewBatch(*meshRenderer, meshRenderer->meshes);
  // Added in our engine implementation (ren_HiddenUnits): units behind a hill, painted on the ground while the head's
  // depth holds the ground alone, so every mesh, the water and the effects cover them as they cover the ground. Not in
  // the map editor, which has no option to turn it off.
  if (
    moho::HiddenUnits& hidden = moho::HiddenUnits::Get(); terrain != nullptr && moho::ren_Terrain &&
    moho::ren_TerrainSurface && !RenderAdditionsDisabled() && moho::ed_Hook == nullptr && hidden.IsActive()
  ) {
    moho::IWldTerrainRes* const hiddenMap = moho::REN_GetTerrainRes();
    moho::CHeightField* const hiddenField =
      (hiddenMap != nullptr && hiddenMap->mMap != nullptr) ? hiddenMap->mMap->mHeightField.get() : nullptr;
    if (hiddenField != nullptr) {
      const scfa::gal::RenderProfileScope profileHidden("HiddenUnits");
      hidden.Render(*mCam, *hiddenField, mHead, mScreenPos.x, mScreenPos.y, mScreenSize.x, mScreenSize.y);
    }
  }
  // Dynamic lights: the glowing unit and projectile meshes on screen become lights, and the shadow casters of the next
  // frame are listed.
  {
    const scfa::gal::RenderProfileScope profileLightMeshes("LightsMeshes"); // render profile: glowing meshes as lights
    moho::lights::FeedMeshes(static_cast<float>(moho::REN_GetGameTick()) + moho::REN_GetSimDeltaSeconds());
  }
  // FAF: the wave simulation of the water, before RenderWater reads it: the hulls and bodies of the batch push it first
  // once a frame, for the first world view of it (split screen and a second monitor draw more than one)
  if (moho::water::ClaimWaterFrame(*mCam)) {
    {
      const scfa::gal::RenderProfileScope profileWaterFeed(
        "WaterFeed"
      ); // render profile: the hulls and bodies of the batch
      moho::water::FeedWaterFromMeshes(*meshRenderer);
    }
    // Waterfalls and rapids of the rivers (docs/modding/RIVERS.md): particles and foam sources by the game clock,
    // before the simulation steps and takes the foam; the curtains are the beat's (CWldSession::ApplyBeatEffects).
    if (!RenderAdditionsDisabled()) {
      const scfa::gal::RenderProfileScope profileWaterfalls(
        "Waterfalls"
      ); // render profile: the clock and particles of the falls
      moho::water::falls::OnFrame(*mCam);
    }
    {
      const scfa::gal::RenderProfileScope profileWaterStep(
        "WaterStep"
      ); // render profile: the CPU side of the wave simulation
      moho::water::StepWaterSimulation(*mCam);
    }
  }

  {
    const scfa::gal::RenderProfileScope profileReflections("Reflections");
    RenderReflections();
  }
  {
    const scfa::gal::RenderProfileScope profileMeshes("Meshes");
    RenderMeshes(0x14, false);
  }
  if (rangesLate) {
    const scfa::gal::RenderProfileScope profileGround("GroundInterface");
    ground.MarkUnits(*mCam);
  }
  // Added in our engine implementation (ren_Weather): the snow on the ground, then wet ground, puddles and the snow on
  // units, before ambient occlusion, the lights and the clouds' shadows fall on all of them alike.
  if (weatherActive) {
    weather.RenderGroundSnow(*mCam, *terrain);
    const bool sunShadow = moho::ren_Shadows && moho::shadow_Fidelity != 0 && mShadowRenderer.mShadowCameraValid;
    moho::ID3DRenderTarget::SurfaceHandle frame{};
    if (weather.WantsFrame()) {
      std::shared_ptr<moho::ID3DRenderTarget> headTarget{};
      if (moho::D3D_GetDevice()->GetWriterLock1(headTarget, mHead); headTarget) {
        (void)headTarget->GetSurface(frame);
      }
    }
    weather.RenderSurface(
      *mCam,
      mScreenPos.x,
      mScreenPos.y,
      mScreenSize.x,
      mScreenSize.y,
      *terrain,
      sunShadow ? &mShadowRenderer : nullptr,
      frame ? &*frame : nullptr
    );
  }
  // Added in our engine implementation (ren_Ao): ambient occlusion from the depth of terrain and
  // the opaque meshes, before effects and water draw over it.
  if (moho::AmbientOcclusionRenderer& occlusion = moho::AmbientOcclusionRenderer::Get(); occlusion.IsActive()) {
    const scfa::gal::RenderProfileScope profileOcclusion("AmbientOcclusion");
    // How far the shadow map reaches: terrain shadows take over beyond it, and stay off with shadows off.
    const float shadowReach = (!moho::ren_Shadows || moho::shadow_Fidelity == 0) ? -1.0f
      : mShadowRenderer.mShadowCameraValid ? moho::ren_ShadowCoeff * worldView->mView->CameraGetTargetZoom()
                                           : 0.0f;
    occlusion.Render(
      *mCam,
      mScreenPos.x,
      mScreenPos.y,
      mScreenSize.x,
      mScreenSize.y,
      shadowReach,
      shadowReach > 0.0f ? &mShadowRenderer : nullptr
    );
  }
  // Added in our engine implementation (ren_DynamicLights): light from explosions, weapons and engines on the
  // ground and the opaque meshes, from the same depth, before effects and water draw over it.
  if (moho::DynamicLights& lights = moho::DynamicLights::Get(); lights.IsActive()) {
    const scfa::gal::RenderProfileScope profileLights("DynamicLights");
    // the frame so far, so the light fills only the room left up to white above each pixel; not without a lamp in view
    moho::ID3DRenderTarget::SurfaceHandle frameCopy{};
    if (
      mPrimaryTargetLocks[mHead] && (moho::ren_LightCopySkip < 2 || lights.InView(*mCam, mScreenSize.x, mScreenSize.y))
    ) {
      moho::CD3DDevice* const lightsDevice = moho::D3D_GetDevice();
      std::shared_ptr<moho::ID3DRenderTarget> headTarget{};
      lightsDevice->GetWriterLock1(headTarget, mHead);
      lightsDevice->SetViewRect(headTarget.get(), mPrimaryTargetLocks[mHead].get(), nullptr, nullptr);
      (void)mPrimaryTargetLocks[mHead]->GetSurface(frameCopy);
      lightsDevice->SetRenderTarget2(mHead, false, 0, 1.0f, 0);
      SetViewportToLocalScreen();
    }
    lights.Render(*mCam, mScreenPos.x, mScreenPos.y, mScreenSize.x, mScreenSize.y, frameCopy ? &*frameCopy : nullptr);
  }
  // Added in our engine implementation (ren_RayBounce): one bounce of diffuse light by ray, from the lit frame so
  // far, before effects and water draw over it; with lamps to put over the frame, from a copy of it in the refraction
  // copy, which the water copies again later (ren_LightCopySkip). Only with the ground drawn (ren_Terrain; the terrain
  // pass publishes this frame's ray scene through the shadow renderer) and at high fidelity (where the water copies the
  // frame into the refraction copy again before it draws).
  if (
    moho::BounceLight& bounce = moho::BounceLight::Get(); moho::ren_Terrain && terrain != nullptr &&
    moho::graphics_Fidelity >= 2 && bounce.IsActive() && mPrimaryTargetLocks[mHead]
  ) {
    const scfa::gal::RenderProfileScope profileBounce("BounceLight");
    moho::CD3DDevice* const bounceDevice = moho::D3D_GetDevice();
    std::shared_ptr<moho::ID3DRenderTarget> headTarget{};
    bounceDevice->GetWriterLock1(headTarget, mHead);
    moho::ID3DRenderTarget::SurfaceHandle frame{};
    const bool frameIsCopy = moho::LightLayer::Get().NeedsFrameCopy(*mCam, mScreenSize.x, mScreenSize.y);
    if (frameIsCopy) {
      bounceDevice->SetViewRect(headTarget.get(), mPrimaryTargetLocks[mHead].get(), nullptr, nullptr);
      (void)mPrimaryTargetLocks[mHead]->GetSurface(frame);
      bounceDevice->SetRenderTarget2(mHead, false, 0, 1.0f, 0);
      SetViewportToLocalScreen();
    } else {
      (void)headTarget->GetSurface(frame);
    }
    if (frame) {
      const moho::IWldTerrainRes* const bounceMap = moho::REN_GetTerrainRes();
      const float waterLevel =
        (bounceMap != nullptr && bounceMap->IsWaterEnabled()) ? bounceMap->GetWaterElevation() : -1.0e9f;
      bounce.Render(*mCam, *frame, frameIsCopy, waterLevel, mScreenPos.x, mScreenPos.y, mScreenSize.x, mScreenSize.y);
    }
  }
  // Added in our engine implementation (ren_LightLayer): light that waited for a call above that didn't come.
  moho::LightLayer::Get().EndView(*mCam, mScreenPos.x, mScreenPos.y, mScreenSize.x, mScreenSize.y);
  // the overlay needs it only for order lines (Shift, or pre-orders) over tufts that draw
  bool linesOverGrass =
    grassActive && (moho::MAUI_KeyIsDown(moho::MKEY_SHIFT) || moho::UserUnit::HasAnyTransportPreOrders());
  if (linesOverGrass) {
    moho::IWldTerrainRes* const map = moho::REN_GetTerrainRes();
    moho::CHeightField* const field =
      (map != nullptr && map->mMap != nullptr) ? map->mMap->mHeightField.get() : nullptr;
    linesOverGrass = field != nullptr &&
      moho::GrassCover::TuftsInReach(
                       *mCam, *field, map->IsWaterEnabled() ? map->GetWaterElevation() : -1.0e9f, mScreenSize.y
      );
  }
  if (rangesLate || linesOverGrass) {
    const scfa::gal::RenderProfileScope profileGround("GroundInterface");
    ground.KeepBelowGrass();
  }
  // Added in our engine implementation (ren_Clouds): the clouds' shadows on the opaque scene, before effects and water,
  // and before the grass, whose colour is the shaded ground's and whose stones' own shadows are fainter under a cloud.
  if (terrain != nullptr) {
    moho::SkySim::Get().RenderCloudShadows(
      *mCam,
      (moho::ren_Shadows && moho::shadow_Fidelity != 0 && mShadowRenderer.mShadowCameraValid) ? &mShadowRenderer
                                                                                              : nullptr,
      grassActive || moho::WreckGround::Get().IsActive() || moho::HitMarks::Get().IsActive()
    );
  }
  // Added in our engine implementation (ren_HitMarks): the craters and burnt ground of hits on lying snow, under the
  // wrecks'. Those on the ground are drawn with it (RenderCompositeTerrain).
  if (terrain != nullptr) {
    RenderHitMarks(true);
  }
  // Added in our engine implementation (ren_WreckGround): scorched ground and pieces of metal round wrecks, before the
  // grass, which takes the ground's colour and so is burnt there too.
  if (
    moho::WreckGround& wrecks = moho::WreckGround::Get(); moho::ren_Terrain && terrain != nullptr && wrecks.IsActive()
  ) {
    moho::IWldTerrainRes* const map = moho::REN_GetTerrainRes();
    if (map != nullptr && map->mMap != nullptr) {
      const scfa::gal::RenderProfileScope profileWrecks("WreckGround");
      wrecks.Render(
        *mCam, *map->mMap, moho::SkySim::Get().SunOnGround(), mScreenPos.x, mScreenPos.y, mScreenSize.x, mScreenSize.y
      );
    }
  }
  // Added in our engine implementation (ren_Grass): tufts of grass on grassy ground near the camera, coloured from the
  // lit ground under them (a fresh copy of the frame: bounce light, wet ground, snow and clouds' shadows included).
  if (
    moho::GrassCover& grass = moho::GrassCover::Get();
    moho::ren_Terrain && terrain != nullptr && grass.IsActive() && mPrimaryTargetLocks[mHead]
  ) {
    moho::IWldTerrainRes* const grassMap = moho::REN_GetTerrainRes();
    moho::CHeightField* const grassField =
      (grassMap != nullptr && grassMap->mMap != nullptr) ? grassMap->mMap->mHeightField.get() : nullptr;
    if (grassField != nullptr) {
      const scfa::gal::RenderProfileScope profileGrass("Grass");
      moho::CD3DDevice* const grassDevice = moho::D3D_GetDevice();
      std::shared_ptr<moho::ID3DRenderTarget> headTarget{};
      grassDevice->GetWriterLock1(headTarget, mHead);
      grassDevice->SetViewRect(headTarget.get(), mPrimaryTargetLocks[mHead].get(), nullptr, nullptr);
      moho::ID3DRenderTarget::SurfaceHandle frameCopy{};
      (void)mPrimaryTargetLocks[mHead]->GetSurface(frameCopy);
      grassDevice->SetRenderTarget2(mHead, false, 0, 1.0f, 0);
      SetViewportToLocalScreen();
      if (frameCopy) {
        const float waterLevel = (grassMap->IsWaterEnabled()) ? grassMap->GetWaterElevation() : -1.0e9f;
        grass.Render(
          *mCam,
          *frameCopy,
          *grassField,
          &grassMap->GetStratumMaterial(),
          waterLevel,
          moho::SkySim::Get().SunOnGround(),
          mScreenPos.x,
          mScreenPos.y,
          mScreenSize.x,
          mScreenSize.y
        );
      }
    }
  }
  // Added in our engine implementation (ren_GroundInterface): the rings over the grass and the light on the ground,
  // then what stands on the ground back over them.
  if (rangesLate) {
    const scfa::gal::RenderProfileScope profileRanges("Ranges");
    moho::ID3DRenderTarget::SurfaceHandle frameCopy{};
    {
      moho::CD3DDevice* const ringDevice = moho::D3D_GetDevice();
      std::shared_ptr<moho::ID3DRenderTarget> headTarget{};
      ringDevice->GetWriterLock1(headTarget, mHead);
      ringDevice->SetViewRect(headTarget.get(), mPrimaryTargetLocks[mHead].get(), nullptr, nullptr);
      (void)mPrimaryTargetLocks[mHead]->GetSurface(frameCopy);
      ringDevice->SetRenderTarget2(mHead, false, 0, 1.0f, 0);
      SetViewportToLocalScreen();
    }
    const moho::GroundInterface::DepthScope belowGrass;
    moho::HdrRenderer::Get().BeginInterface();
    mRangeRenderer.RenderInView(
      rangeSession, rangeCamera, static_cast<unsigned int>(head), moho::REN_GetSimDeltaSeconds(), rangeView
    );
    if (frameCopy) {
      ground.RestoreUnits(*frameCopy); // inside the interface pass, so units aren't taken for interface
    }
    moho::HdrRenderer::Get().EndInterface();
  }
  {
    const scfa::gal::RenderProfileScope profileEffects("Effects");
    RenderEffects(true);
  }
  {
    const scfa::gal::RenderProfileScope profileMeshes("Meshes");
    RenderMeshes(0x18, false);
  }
  FogOff();

  if (terrain != nullptr) {
    const scfa::gal::RenderProfileScope profileWater("Water");
    RenderWaterMask(terrain);
    RenderCopyForRefraction(false);
    // Fog density tracks the camera zoom, it is not a constant.
    FogOn(worldView->mView->CameraGetZoom());
    RenderWater(terrain);
  }
  // Added in our engine implementation (ren_Atmosphere): height fog lit by the sun over everything drawn so
  // far, water included, from the same depth (the water's surface is found from its height).
  if (moho::Atmosphere& atmosphere = moho::Atmosphere::Get(); terrain != nullptr && atmosphere.IsActive()) {
    const scfa::gal::RenderProfileScope profileAtmosphere("Atmosphere");
    atmosphere.Render(
      *mCam,
      worldView->mView->CameraGetZoom(),
      worldView->mView->GetMaxZoom(),
      mScreenPos.x,
      mScreenPos.y,
      mScreenSize.x,
      mScreenSize.y
    );
  }
  // Added in our engine implementation (ren_Weather): the rain on the water, then the falling rain or snow,
  // in front of the fog.
  if (weatherActive) {
    weather.RenderWaterRain(*mCam);
    weather.RenderPrecipitation(
      *mCam,
      worldView->mView->CameraGetZoom(),
      mScreenPos.x,
      mScreenPos.y,
      mScreenSize.x,
      mScreenSize.y,
      mPrimBatcher.get()
    );
  }

  // The playable-boundary pass and the UI selection pass, in that order,
  // between RenderWater and the 0x24 mesh bucket.
  //
  // The fifth argument is the smoothed frame time, not the sim delta - the
  // blinky-box cycle advances on wall-clock frame time while the bracket
  // geometry interpolates on `sDeltaFrame`. The per-iteration world view is
  // written once per loop iteration, alongside `mCam`, and both are cleared
  // together. Nothing ever writes it as a session, so reading a session from it
  // handed all three passes a permanent nullptr and the playable boundary, the
  // UI selection pass and the fog of war never ran.
  moho::CWldSession* const renderSession = moho::WLD_GetActiveSession();
  // Added in our engine implementation (ren_Hdr): the interface drawn here keeps the 8-bit picture's
  // colours (HdrRenderer).
  moho::HdrRenderer::Get().BeginInterface();
  if (moho::ren_PlayableBoundary && renderSession != nullptr && worldView->mView != nullptr) {
    moho::RenderPlayableBoundary(static_cast<unsigned int>(head), mBoundaryRenderer, *renderSession, *mCam);
  }

  if (moho::ren_Ui) {
    const scfa::gal::RenderProfileScope profileRenUi("WorldUi");
    moho::RenUI(
      renderSession, mCam, mPrimBatcher.get(), moho::REN_GetSimDeltaSeconds(), moho::REN_GetWeightedFrameSeconds()
    );
  }
  moho::HdrRenderer::Get().EndInterface();

  {
    const scfa::gal::RenderProfileScope profileMeshes("Meshes");
    RenderMeshes(0x24, false);
  }
  {
    const scfa::gal::RenderProfileScope profileEffects("Effects");
    RenderEffects(false);
  }
  {
    const scfa::gal::RenderProfileScope profileMeshes("Meshes");
    RenderMeshes(0x28, false);
  }
  // Added in our engine implementation (ren_ShieldRipples): the waves of hits on shield domes, over the shields.
  if (moho::ShieldRipples& ripples = moho::ShieldRipples::Get(); !RenderAdditionsDisabled() && ripples.IsActive()) {
    const scfa::gal::RenderProfileScope profileRipples("ShieldRipples");
    moho::IWldTerrainRes* const map = moho::REN_GetTerrainRes();
    ripples.Render(*mCam, map != nullptr && map->IsWaterEnabled() ? map->GetWaterElevation() : -1.0e9f);
  }

  // Fog is dropped *before* the refracting-effects pass, not after it. Emitting
  // RenderRefractingEffects first (as this did) rendered it with the terrain
  // fog state still bound.
  FogOff();

  // Not yet wired: the fog-of-war overlay, between FogOff and the
  // refracting-effects pass.
  //
  //               (focus army unset -> no fog of war to draw)
  // `ren_FogOfWarHidden` (added in our engine implementation): the map editor's "Hide the fog"
  // leaves the overlay out.
  if (moho::ren_FogOfWar && !moho::ren_FogOfWarHidden && renderSession != nullptr && renderSession->FocusArmy != -1) {
    const scfa::gal::RenderProfileScope profileFog("FogOfWar");
    moho::HdrRenderer::Get().CutInterface(); // Added in our engine implementation (ren_Hdr)
    moho::RenderFogOfWar(
      *renderSession, mVisionRenderer, static_cast<unsigned int>(head), *mCam, moho::REN_GetSimDeltaSeconds()
    );
    scfa::gal::Device::GetInstance()->Clear(false, false, true, 0xFFFFFFFFu, 1.0f, 0);
  }

  {
    const scfa::gal::RenderProfileScope profileRefraction("Refraction");
    RenderRefractingEffects();
  }

  // Added in our engine implementation (ren_HdrAutoExposure): the map's outline as this view projects it, so the meter
  // leaves out the dark beyond its edge.
  {
    const float* meterArea = nullptr;
    float corners[12]{};
    const moho::IWldTerrainRes* const meterMap = moho::REN_GetTerrainRes();
    moho::CHeightField* const meterField =
      (meterMap != nullptr && meterMap->mMap != nullptr) ? meterMap->mMap->mHeightField.get() : nullptr;
    if (meterField != nullptr && meterField->Width() > 1 && meterField->Height() > 1 && mCam != nullptr) {
      const std::int32_t last[2] = {meterField->Width() - 1, meterField->Height() - 1};
      const VMatrix4& m = mCam->viewProjection;
      for (int k = 0; k < 4; ++k) {
        const std::int32_t cx = (k == 1 || k == 2) ? last[0] : 0;
        const std::int32_t cz = (k >= 2) ? last[1] : 0;
        const float x = static_cast<float>(cx);
        const float y = static_cast<float>(*meterField->GetArrayAt(cx, cz)) * (1.0f / 128.0f);
        const float z = static_cast<float>(cz);
        corners[k * 3] = x * m.r[0].x + y * m.r[1].x + z * m.r[2].x + m.r[3].x;
        corners[k * 3 + 1] = x * m.r[0].y + y * m.r[1].y + z * m.r[2].y + m.r[3].y;
        corners[k * 3 + 2] = x * m.r[0].w + y * m.r[1].w + z * m.r[2].w + m.r[3].w;
      }
      meterArea = corners;
    }
    // The strategic view is a map to read, not a scene to adapt to: the exposure settles at none from 250 to 700
    // units of ground across the view, or from 50 to 80 % of the farthest zoom on a small map.
    const float zoom = worldView->mView->CameraGetZoom();
    const float farthest = std::max(worldView->mView->GetMaxZoom(), 1.0f);
    const float settle = std::max((zoom - 250.0f) / 450.0f, (zoom / farthest - 0.5f) / 0.3f);
    moho::HdrRenderer::Get().SetMeterArea(meterArea, std::clamp(settle, 0.0f, 1.0f));
  }
  // The world view's own overlay pass, dispatched through the `IRenderWorldView`
  // this loop seeded. This is the dispatch that
  // draws the overlays for an ordinary perspective view; the one in
  // `Cartographic::Render` only ever runs for a view whose orthographic flag is
  // set, which is the minimap and whichever view the player has toggled into
  // cartographic mode.
  // ren_Hdr: the float frame into the head; the post passes work on the head. With ren_OutputDirect, into the copy of
  // it that the temporal anti-aliasing reads, which then writes the head.
  const bool inFrameCopy =
    moho::HdrRenderer::Get().EndView(moho::ren_OutputDirect != 0 && moho::TemporalAA::Get().Pending());
  // Added in our engine implementation (render scale): the view's world is finished. It is upscaled into the back
  // buffer first; the post effects then run on the upscaled image (they sharpen it, and ren_RenderScaleSharpness
  // stays out of the way), and the overlay is drawn at the window's size.
  bool scaledViewResolved = false;
  if (sScaledWorldScope != nullptr) {
    const scfa::gal::RenderProfileScope profileRenderScale("RenderScale");
    scaledViewResolved = sScaledWorldScope->Suspend(scfa::gal::Device::GetInstance());
  }
  if (scaledViewResolved) {
    UpdateRenderViewportCoordinates();
  }
  // ren_RenderScaleFast: its one pass took the place of FXAA and Post, and of their copies of the whole head; the
  // overlays below are drawn at the screen's resolution as ever.
  if (!scaledViewResolved || !sScaledWorldScope->UsesFastScale()) {
    RenderWorldViewPostEffects(inFrameCopy);
  }
  mCam = unjitteredCamera;           // ren_Taa: overlays stay pixel-exact
  UpdateRenderViewportCoordinates(); // ren_RenderScale: the view's full rectangle again
  if (scaledViewResolved) {
    // Putting the native head back (REN_EndScaledWorld) and the upscale reset the device's viewport to the whole head;
    // the overlay below is built for this view's rectangle (its pixel projection spans the view), so in a split screen
    // its icons, life bars and rings came out stretched over the whole window.
    SetViewportToLocalScreen();
  }
  moho::TemporalAA::Get().EndView(); // a frame the resolve didn't take is not left pending for another view

  if (moho::ren_Ui && worldView->mView != nullptr) {
    const scfa::gal::RenderProfileScope profileViewOverlay("ViewOverlay");
    // Added in our engine implementation (render scale): Temporal AA at a lower resolution leaves the smaller world's
    // depth in the head's own, and the outlines of queued buildings would be compared with other points of the world.
    // Without a depth that fits they are drawn whole. The other render scale draws the world into targets of its own.
    const bool worldDepthFits = scfa::gal::WorldDepthFitsView(worldSize[0], worldSize[1], mScreenSize.x, mScreenSize.y);
    if (!scaledViewResolved && !worldDepthFits) {
      SetViewportToLocalScreen(); // a clear covers the viewport, so another view's part stays
      scfa::gal::Device::GetInstance()->Clear(false, true, false, 0U, 1.0f, 0);
    }
    // Added in our engine implementation (ren_GroundInterface): grass doesn't hide order lines.
    std::optional<moho::GroundInterface::DepthScope> belowGrass;
    if (!scaledViewResolved && linesOverGrass && worldDepthFits) {
      belowGrass.emplace();
    }
    worldView->mView->Render(
      mPrimBatcher.get(),
      static_cast<int>(moho::REN_GetGameTick()),
      moho::REN_GetSimDeltaSeconds(),
      moho::REN_GetWeightedFrameSeconds()
    );
  }

  // Unit-silhouette overlay, for the first view only, with this view's camera
  // (`mCam`) and the head the loop draws. The loop clears the
  // camera after every view, so the pass can't run after it.
  if (moho::ren_UnitSilhouette && worldView == begin) {
    mSilhouetteRenderer.Render(*mCam, head);
  }

  // Per-view debug-canvas overlay pass. Binary: resets the 2D draw origin to
  // local screen space unconditionally, then - only while a world session is
  // active - renders and releases the session's tick and beat debug canvases in
  // turn.
  //
  // Not yet modelled: the unconditional tail that follows this (reached whether
  // or not a session was active) additionally renders and clears the viewport's
  // OWN debug canvas (`mDebugCanvas`) and runs cleanup this pass does
  // not cover. Left out rather than guessed.
  SetViewportToLocalScreen();
  // Added in our engine implementation (ren_GeometryDebug): the ground's tint, over this view.
  moho::geomdebug::DrawGround(mPrimBatcher.get(), groundMeshCamera, *mCam);
  if (moho::CWldSession* const activeSession = moho::WLD_GetActiveSession(); activeSession != nullptr) {
    if (
      std::shared_ptr<moho::CDebugCanvas> tickCanvas = activeSession->GetTickDebugCanvas(); tickCanvas.get() != nullptr
    ) {
      tickCanvas.get()->Render(mPrimBatcher.get(), *mCam, mScreenSize.x, mScreenSize.y);
      tickCanvas.reset();
    }

    if (
      std::shared_ptr<moho::CDebugCanvas> beatCanvas = activeSession->GetBeatDebugCanvas(); beatCanvas.get() != nullptr
    ) {
      beatCanvas.get()->Render(mPrimBatcher.get(), *mCam, mScreenSize.x, mScreenSize.y);
      beatCanvas.reset();
    }
  }

  mCam = nullptr;
}

/**
 * Makes `head` current and runs the world pass - terrain, reflections, meshes, effects, water, shadows - for each view
 * in `worldViews` that draws on it, then the cartographic views, the silhouettes, bloom and the UI.
 */
void moho::WRenViewport::Render(
  const int head,
  fa::vector<SWorldViewInfo>& worldViews
)
{
  moho::CD3DDevice* const device = moho::D3D_GetDevice();
  if (device == nullptr) {
    return;
  }

  scfa::gal::Device* const galDevice = device->GetGalDevice();

  // `ren_RegenShore` is a one-shot request: latched and cleared here, then
  // handed to the terrain's render-context update as its regenerate flag. The
  // shoreline is otherwise built once, when the terrain is created.
  const bool regenerateShoreline = moho::ren_RegenShore;
  moho::ren_RegenShore = false;

  // Clamp the requested fidelity into the range this adapter actually supports.
  if (moho::graphics_Fidelity >= moho::graphics_FidelitySupported) {
    moho::graphics_Fidelity = moho::graphics_FidelitySupported;
  }
  if (moho::graphics_Fidelity < 0) {
    moho::graphics_Fidelity = 0;
  }

  mHead = head;

  if (moho::ren_RenderNothing) {
    return;
  }

  // ---- Per-head device setup -----------------------------------------------
  // This block runs before any world-view work and unconditionally, which is
  // what makes a frame renderable at all: `SetRenderTarget2` is the only thing
  // on the D3D9 path that binds a depth-stencil surface (it reaches
  // `CD3DDevice::SetRenderTarget1` -> `DeviceD3D9::ClearTarget` ->
  // `SetDepthStencilSurface`). The device is created with
  // `EnableAutoDepthStencil = 0`, so until this runs once, any clear that asks
  // for Z or stencil - such as the one `CD3DDevice::Paint` issues while the
  // window is being resized - fails with D3DERR_INVALIDCALL and the GAL throws.
  moho::IUIManager* const uiManager = moho::ren_Ui ? moho::UI_GetManager() : nullptr;
  if (uiManager != nullptr) {
    uiManager->ValidateFrame(head);
  }

  if (galDevice != nullptr) {
    (void)galDevice->SetWireframeState(moho::ren_ShowWireframe);
  }

  device->BeginScene();

  mThumbnailRenderer.ProcessPendingRequests();

  // Added in our engine implementation (moho::gViewportBeforeFrame): the map editor's own offscreen views, before
  // the head is bound.
  if (moho::gViewportBeforeFrame != nullptr) {
    moho::gViewportBeforeFrame(mHead);
  }

  device->SetRenderTarget2(mHead, true, 0, 1.0f, 0);

  if (uiManager != nullptr) {
    // Batcher read straight out of the viewport.
    const scfa::gal::RenderProfileScope profileUiFrames("UiFrames");
    uiManager->RenderFrames(mHead, mPrimBatcher.get());
  }

  // Range-ring category filter, refreshed from the session's overlay filters
  // before any world view draws.
  if (
    moho::CWldSession* const session = moho::WLD_GetActiveSession();
    session != nullptr && moho::ren_Ranges && !RenderAdditionsDisabled()
  ) {
    mRangeRenderer.MoveCategories(session->mOverlayFilters);
  }

  // Lazy terrain finalize.
  //
  // `Finalize` is where the terrain's D3D-side runtime is built: the two
  // stratum-mask sheets, the water-map sheet, and -- via `InitNormalMap` --
  // the normal-map tile sheets. It cannot run on the loader thread, so the
  // render thread does it once, the first frame after a map load, gated on the
  // ready flag `Finalize` itself sets.
  //
  // `MapLoad` deliberately does not call it, and this was the only dispatch
  // site, so with the block missing `Finalize` never ran at all:
  // `GetNormalMapCount()` stayed 0, the `TTerrainBasis` tile loop in every
  // fidelity's `DrawTerrainNormals` never executed, the normals target's B/A
  // channels stayed zero, and frame.fx's `BasisPS` reconstructed
  // `baseNormal.y = sqrt(1 - x*x - z*z)` from them -- which is why lit terrain
  // came out near-black while meshes shaded normally.
  if (
    moho::IWldTerrainRes* const terrainRes = moho::REN_GetTerrainRes();
    terrainRes != nullptr && !RenderAdditionsDisabled()
  ) {
    if (!terrainRes->GetBool()) {
      ::OutputDebugStringA("[TERRDIAG] Finalize: entering\n");
      const bool finalized = terrainRes->Finalize();
      char probe[64];
      (void)std::snprintf(probe, sizeof(probe), "[TERRDIAG] Finalize: returned %d\n", finalized ? 1 : 0);
      ::OutputDebugStringA(probe);
    }
  }

  // Re-center border mesh stances over the active terrain every frame.
  mMapImager.UpdateMeshStances();

  // An empty world-view list skips only the per-view loop - it is not a return.
  // Of the 61 jumps in this function exactly one leaves before the tail:
  // `ren_RenderNothing`, and that one is taken before the scene is ever opened.
  // Returning here instead would strand the scene BeginScene opened above, and
  // the Present that CD3DDevice::Paint issues at the head of the next frame
  // would fail with D3DERR_INVALIDCALL.
  SWorldViewInfo* const begin = worldViews.begin();
  SWorldViewInfo* const end = worldViews.end();

  // Added in our engine implementation (render scale): with a level below 100 % the world views are drawn into smaller
  // targets (the head, the viewport's frame-copy and normal targets and the view rectangles are swapped for scaled
  // ones) and each view is upscaled into the back buffer when its world is done; the frames drawn above and everything
  // after the loop (cartographic view, interface, bloom) stay at the window's size.
  const bool hasWorld = std::any_of(begin, end, [head, begin](const SWorldViewInfo& worldView) {
    return DrawsWorldOn(worldView, head, begin);
  });
  ScaledWorldScope scaledWorld(
    hasWorld, *device, head, mPrimaryTargetLocks[head], mSecondaryTargetLocks[head], mDepthStencilLocks[head]
  );

  gWorldDrawnThisFrame = false;
  for (SWorldViewInfo* worldView = begin; worldView != end; ++worldView) {
    RenderWorldView(worldView, head, begin, regenerateShoreline);
  }

  {
    const scfa::gal::RenderProfileScope profileRenderScale("RenderScale");
    scaledWorld.Finish(galDevice);
  }
  moho::UI_NoteWorldDrawn(gWorldDrawnThisFrame);

  // Every world view has consumed this frame's decal set, so drop the decal
  // manager's pending-changes flag. Without it HasPendingChanges stays set and
  // every view re-tessellates the terrain each frame.
  if (moho::IWldTerrainRes* const decalTerrainRes = moho::REN_GetTerrainRes(); decalTerrainRes != nullptr) {
    static_cast<moho::CDecalManager*>(decalTerrainRes->GetDecalManager())->ClearPendingChanges();
  }

  // FXAA, sharpening and grading run inside each world view, before its overlays
  // (RenderWorldViewPostEffects).

  // Shared tail, reached from the per-view loop, from the empty-list jump and
  // from the ren_Oblivion jump alike.
  UpdateRenderViewportCoordinates();

  // Cartographic ("strategic"/top-down) pass. The return value (outline-overlay
  // draw count) is unused by this caller.
  {
    const scfa::gal::RenderProfileScope profileCartographic("Cartographic");
    (void)RenderCartographic(head, worldViews);
  }

  // Dynamic lights debug view (ren_DynLightsView): the light grid over the world, before the UI.
  if (mCam != nullptr) {
    moho::lights::DrawDebugView(*mCam, mPrimBatcher.get());
  }

  // Draw the UI control tree over the rendered viewport.
  //
  // This call was missing, and it is the whole reason the window rendered
  // black: CUIManager::RenderFrames/DrawUI were never reached, so the control
  // tree - the entire front end - was never drawn.
  if (moho::ren_Ui) {
    if (moho::IUIManager* const uiManager = moho::UI_GetManager(); uiManager != nullptr) {
      SCFA_PROFILE_ZONE_NAMED("UI");
      const scfa::gal::RenderProfileScope profileDrawUi("DrawUi");
      // Added in our engine implementation (Remastered UI look): the world behind the glass panels, blurred; with no
      // world drawn (the menus) the back buffer holds only its clear, and blurring it would change nothing.
      if (gWorldDrawnThisFrame) {
        moho::REN_RenderUiBackdrop(mHead);
      }
      uiManager->DrawUI(mHead, mPrimBatcher.get());
    }
  }

  // Bloom post-process pass. Binary gates it on
  // `!ren_Oblivion && ren_Bloom && !ren_ShowNormals` and runs it on the active
  // head's bloom renderer. It becomes the glow-copy bias inside DoBloom.
  // Changed in our engine implementation: only after a world was drawn. The bloom brightens the world's glowing parts;
  // in the menus there is none, and its full-screen passes cost a weak graphics chip a large part of each frame.
  // Added in our engine implementation (ren_HdrBloomRoom): over a frame the HDR pass mapped, the bloom fills only the
  // room left up to white.
  const float bloomRoom = moho::HdrRenderer::Get().TakeMapped() ? moho::effectcover::BloomRoom() : 0.0f;
  if (!moho::ren_Oblivion && moho::ren_Bloom && !moho::ren_ShowNormals && gWorldDrawnThisFrame) {
    moho::IWldTerrainRes* const bloomTerrainRes = moho::REN_GetTerrainRes();
    const float bloomAmount = bloomTerrainRes != nullptr ? bloomTerrainRes->GetBloom() : 0.0f;
    {
      const scfa::gal::RenderProfileScope profileBloom("Bloom");
      mBloomRenderers[mHead].DoBloom(bloomAmount, bloomRoom);
    }
    // Added in our engine implementation (ren_BloomWide): a wide, soft glow from the
    // bloom's own result, on Direct3D 12 and Vulkan.
    if (
      moho::WideBloomRenderer& wide = moho::WideBloomRenderer::Get(mHead); !RenderAdditionsDisabled() && wide.IsActive()
    ) {
      const scfa::gal::RenderProfileScope profileBloomWide("BloomWide");
      const moho::CBloomRenderer& bloom = mBloomRenderers[mHead];
      wide.Render(
        mHead, bloom.mRenderTargets[0], static_cast<int>(bloom.mWidth), static_cast<int>(bloom.mHeight), bloomRoom
      );
    }
  }

  // UI-overlay + debug-HUD pass, handed the same world views.
  {
    const scfa::gal::RenderProfileScope profileRenderUi("RenderUi");
    RenderUI(worldViews);
  }

  // Close the scene opened before the thumbnail pass.
  device->EndScene();

  // Conditionally dump the just-rendered frame to a numbered screenshot file.
  // It is a no-op unless frame dumping has been armed via `dump_frameRate`.
  moho::REN_MaybeDumpFrame(mPrimaryTargetLocks[0].get());
}

/**
 * Binds the active head's sky render target and viewport rectangle, resolves the active terrain's SkyDome, ensures its
 * render resources exist, then runs the atmosphere, decal, cirrus, and cumulus passes for this viewport's camera.
 */
void moho::WRenViewport::RenderSkyDome()
{

  moho::CD3DDevice* device = moho::D3D_GetDevice();
  device->SetRenderTarget2(mHead, false, 0, 1.0f, 0);

  device = moho::D3D_GetDevice();
  device->SetViewport(&mScreenPos, &mScreenSize, 0.0f, 1.0f);

  moho::SkyDome& skyDome = moho::REN_GetTerrainRes()->GetSkyDome();

  // The dispatcher hands the cumulus pass an empty per-cloud instance stream;
  // the producer that fills it is a separate (unrecovered) upload path.
  const fa::vector<moho::SkyDome::CumulusVertex> cumulusVertices{};

  const moho::GeomCamera3& cam = *mCam;
  const float simDeltaSeconds = moho::REN_GetSimDeltaSeconds();
  const int gameTick = moho::REN_GetGameTick();

  // loop) fires 787x per run while a probe placed immediately AFTER this call
  // fires 0x, so RenderSkyDome throws every frame and aborts the whole world
  // pass before terrain/mesh/water ever draw -- which is why the HUD renders
  // but the 3D viewport is empty. Step markers to find which call throws.

  skyDome.CreateRenderAbility();
  // Added in our engine implementation (ren_SkySim): the computed sky takes the gradient's place; the map's sky
  // decals and then the clouds (ren_Clouds) draw over it.
  const float skySeconds = (static_cast<float>(gameTick) + simDeltaSeconds) * 0.1f; // ticks are 0.1 s
  if (!moho::SkySim::Get().Render(cam, skyDome, skySeconds, mScreenPos.x, mScreenPos.y, mScreenSize.x, mScreenSize.y)) {
    skyDome.RenderAtmosphere(cam);
  } else {
    if (moho::SkySim::Get().IsHidden()) {
      return; // the ground covers it all
    }
    if (moho::ren_SkySimDecals != 0) {
      skyDome.RenderDecals(cam);
    }
    // ren_Clouds replaces the map's cirrus and cumulus layers, and covers the sun's disc and the decals.
    if (moho::SkySim::Get().RenderClouds()) {
      return;
    }
    skyDome.RenderCirrus(gameTick, simDeltaSeconds, cam);
    skyDome.RenderCumulus(mHead, simDeltaSeconds, cam, cumulusVertices);
    return;
  }
  skyDome.RenderDecals(cam);
  skyDome.RenderCirrus(gameTick, simDeltaSeconds, cam);
  skyDome.RenderCumulus(mHead, simDeltaSeconds, cam, cumulusVertices);
}

/**
 * Binds the active viewport render target and viewport lanes, renders terrain normal-composite data with optional
 * shadow lane, then emits terrain skirt geometry for the same frame.
 */
void moho::WRenViewport::RenderCompositeTerrain(
  TerrainCommon* const terrain
)
{
  moho::CD3DDevice* const device = moho::D3D_GetDevice();
  device->SetRenderTarget2(mHead, false, 0, 1.0f, 0);
  device->SetColorWriteState(true, false);
  SetViewportToLocalScreen();

  moho::Shadow* const shadowContext =
    mShadowRenderer.mShadowFidelity != 0 && !ShadowsDisabledByEnv() ? &mShadowRenderer : nullptr;

  // Added in our engine implementation (ren_AsyncPipelines): the terrain and its decals draw every frame, so a
  // draw whose pipeline a worker is still building can wait a frame (scfa/gal/PipelineDefer.h); a decal or stratum
  // shader first seen when the camera moved stalled the frame 0.4 s on the driver.
  const scfa::gal::PipelineDeferScope deferPipelines;
  // Added in our engine implementation (ren_Grass): the terrain pass copies the ground before its decals, and the copy
  // after them marks where they lie, so the grass keeps off them.
  moho::GrassCover& grass = moho::GrassCover::Get();
  grass.BeginFrame(mHead, mScreenPos.x, mScreenPos.y, mScreenSize.x, mScreenSize.y);
  (void)terrain->DrawNormals(
    moho::REN_GetGameTick(), moho::REN_GetSimDeltaSeconds(), mPrimaryTargetLocks[mHead], shadowContext
  );
  // Added in our engine implementation (ren_HitMarks): the marks of weapon hits on the ground, before the snow falls on
  // both. They count as decals for the grass, unless it is to stand on them (ren_HitMarksGrass 0).
  const bool marksClearGrass = moho::HitMarks::Get().ClearsGrass();
  if (marksClearGrass) {
    RenderHitMarks(false);
  }
  {
    const scfa::gal::RenderProfileScope profileGrass("TerrainGrassCopy2"); // render profile: the grass's second copy
    grass.CaptureAfterDecals();
  }
  if (!marksClearGrass) {
    RenderHitMarks(false);
  }
  terrain->DrawTerrainSkirt();
}

/**
 * Added in our engine implementation (ren_HitMarks): draws the craters and burnt ground of weapon hits, those on lying
 * snow or those on the ground under it, from a copy of the head for the colour of the ground under them.
 */
void moho::WRenViewport::RenderHitMarks(
  const bool onSnow
)
{
  moho::HitMarks& marks = moho::HitMarks::Get();
  moho::IWldTerrainRes* const map = moho::REN_GetTerrainRes();
  if (
    !moho::ren_Terrain || map == nullptr || map->mMap == nullptr || !mPrimaryTargetLocks[mHead] || !marks.IsActive()
  ) {
    return;
  }
  const scfa::gal::RenderProfileScope profileMarks("HitMarks");
  const moho::HitMarks::Layer layer = onSnow ? moho::HitMarks::Layer::Snow : moho::HitMarks::Layer::Ground;
  if (!marks.Collect(layer, *mCam, *map->mMap, mScreenSize.x, mScreenSize.y)) {
    return;
  }
  moho::CD3DDevice* const device = moho::D3D_GetDevice();
  const auto drawIntoHead = [&] {
    device->SetRenderTarget2(mHead, false, 0, 1.0f, 0);
    if (!onSnow) {
      device->SetColorWriteState(true, false); // as the ground around it is drawn
    }
    SetViewportToLocalScreen();
  };
  // the frame as it is, for the colour of the ground under the marks: the head copied into the view's spare target
  moho::ID3DRenderTarget::SurfaceHandle frame{};
  std::shared_ptr<moho::ID3DRenderTarget> headTarget{};
  device->GetWriterLock1(headTarget, mHead);
  device->SetViewRect(headTarget.get(), mPrimaryTargetLocks[mHead].get(), nullptr, nullptr);
  (void)mPrimaryTargetLocks[mHead]->GetSurface(frame);
  drawIntoHead();
  if (frame) {
    // the clouds' shadows are the frame before's for marks on the ground: this frame's come after the meshes
    marks.Render(
      *mCam,
      *map->mMap,
      *frame,
      moho::SkySim::Get().SunOnGround(),
      mScreenPos.x,
      mScreenPos.y,
      mScreenSize.x,
      mScreenSize.y
    );
  }
  if (!onSnow && moho::Weather::Get().SnowCover() > 0.0f) {
    // The spare target held the ground's normals, which the snow is laid and lit by: they are made again. That draws
    // with the frame effect, while the terrain's skirt, drawn after the marks, expects the terrain's to be chosen.
    TransformTerrainNormals();
    (void)device->SelectFxFile("terrain");
    drawIntoHead();
  }
}

/**
 * Binds active-head water-mask render state (target + viewport), dispatches terrain water-mask rendering for
 * `(gameTick, simDeltaSeconds)`, then restores full color-write state.
 */
void moho::WRenViewport::RenderWaterMask(
  TerrainCommon* const terrain
)
{
  if (!moho::ren_Water || moho::graphics_Fidelity < 2) {
    return;
  }

  CD3DDevice* const device = moho::D3D_GetDevice();
  device->SetRenderTarget2(mHead, false, 0, 1.0f, 0);
  device->SetViewport(&mScreenPos, &mScreenSize, 0.0f, 1.0f);

  // Slot 10, with `sCurGameTick` pushed last and `sDeltaFrame` stored as a
  // float in the slot above it.
  terrain->DrawWaterLine(moho::REN_GetGameTick(), moho::REN_GetSimDeltaSeconds());

  device->SetColorWriteState(true, true);
}

/**
 * Copies the active writer-lock render target into the retained refraction
 * background slot, optionally clamped to the viewport's local-screen rect.
 */
void moho::WRenViewport::RenderCopyForRefraction(
  const bool clampToViewportRect
)
{
  if (moho::graphics_Fidelity < 2) {
    return;
  }

  moho::CD3DDevice* const device = moho::D3D_GetDevice();

  std::shared_ptr<moho::ID3DRenderTarget> sourceLock{};
  device->GetWriterLock1(sourceLock, mHead);

  std::shared_ptr<moho::ID3DRenderTarget> destinationLock = mPrimaryTargetLocks[mHead];

  RECT sourceRect{};
  sourceRect.left = mScreenPos.x;
  sourceRect.top = mScreenPos.y;
  sourceRect.right = mScreenPos.x + mScreenSize.x;
  sourceRect.bottom = mScreenPos.y + mScreenSize.y;

  device->SetViewRect(sourceLock.get(), destinationLock.get(), clampToViewportRect ? &sourceRect : nullptr, nullptr);
}

/**
 * Sets the render target, viewport, and color-write state for one viewport mesh pass, then dispatches either
 * skeleton-debug rendering or the normal mesh batch renderer depending on `ren_ShowSkeletons`.
 */
void moho::WRenViewport::RenderMeshes(
  const int meshFlags,
  const bool mirrored
)
{
  moho::GeomCamera3* const cam = mCam;
  moho::CD3DDevice* const device = moho::D3D_GetDevice();
  device->SetRenderTarget2(mHead, false, 0, 1.0f, 0);
  SetViewportToLocalScreen();
  device->SetColorWriteState(true, true);

  moho::Shadow* const shadowRenderer =
    mShadowRenderer.mShadowFidelity != 0 && !ShadowsDisabledByEnv() ? &mShadowRenderer : nullptr;

  moho::MeshRenderer* const instance = moho::MeshRenderer::GetInstance();
  if (moho::ren_ShowSkeletons) {
    instance->RenderSkeletons(mPrimBatcher.get(), &mDebugCanvas, *cam, true);
    return;
  }

  instance->Render(meshFlags, *cam, shadowRenderer, instance->meshes);
  (void)mirrored;
}

/**
 * When FX are enabled and graphics fidelity is medium or higher, copies the current writer-lock into the refraction
 * background slot, rebinds the active head's render target + local viewport, switches to color-only writes.
 */
void moho::WRenViewport::RenderRefractingEffects()
{
  if (!moho::ren_Fx || moho::graphics_Fidelity < 2) {
    return;
  }

  RenderCopyForRefraction(true);

  moho::CD3DDevice* const device = moho::D3D_GetDevice();
  device->SetRenderTarget2(mHead, false, 0, 1.0f, 0);
  device->SetViewport(&mScreenPos, &mScreenSize, 0.0f, 1.0f);
  device->SetColorWriteState(true, false);

  // The refraction background is the head's primary render target, passed
  // straight through. CWorldParticles::RenderRefractingEffects binds it with
  // the render-target binder, so no cast is involved, pn.pi_} copy is just a
  // shared_ptr copy.
  moho::sWorldParticles.RenderRefractingEffects(
    mCam, moho::REN_GetGameTick(), moho::REN_GetSimDeltaSeconds(), mPrimaryTargetLocks[mHead]
  );
}

/**
 * Binds the viewport render target and viewport lanes for the active head,
 * configures color writes for FX, then renders world-particle effects.
 */
void moho::WRenViewport::RenderEffects(
  const bool renderWaterSurface
)
{
  if (!moho::ren_Fx) {
    return;
  }

  moho::CD3DDevice* const device = moho::D3D_GetDevice();
  device->SetRenderTarget2(mHead, false, 0, 1.0f, 0);
  SetViewportToLocalScreen();
  device->SetColorWriteState(true, false);

  (void)moho::sWorldParticles.RenderEffects(
    mCam, static_cast<char>(renderWaterSurface ? 1 : 0), 0, moho::REN_GetGameTick(), moho::REN_GetSimDeltaSeconds()
  );
}

/**
 * Binds the active viewport head to the water render target, restores the viewport rectangle, and forwards the current
 * frame lanes to terrain water rendering.
 */
void moho::WRenViewport::RenderWater(
  TerrainCommon* const terrain
)
{
  if (!moho::ren_Water) {
    return;
  }

  moho::CD3DDevice* const device = moho::D3D_GetDevice();
  device->SetRenderTarget2(mHead, false, 0, 1.0f, 0);
  SetViewportToLocalScreen();
  device->SetColorWriteState(true, true);

  // Slot 11. The two render targets are retained by value across the call:
  // refraction from mPrimaryTargetLocks[head], reflection from
  // mSecondaryTargetLocks[head].
  const std::int32_t head = mHead;
  // FAF: with a Water Quality level that resizes the reflection target the sea samples that target instead
  // (docs/graphics/WATER_SIMULATION.md).
  const moho::water::ReflectionTarget scaledReflection = moho::water::AcquireReflectionTarget(
    head, device->GetHeadWidth(static_cast<unsigned int>(head)), device->GetHeadHeight(static_cast<unsigned int>(head))
  );
  // FAF: the scene depth, the parameters and the sun shadow map for what the water shows of the scene around it
  // (docs/graphics/WATER_REFLECTIONS.md). They are bound once for every level the water pass then draws.
  moho::water::BindWaterReflections(
    device->GetGalDevice(),
    *mCam,
    mShadowRenderer.mShadowFidelity != 0 && !ShadowsDisabledByEnv() ? &mShadowRenderer : nullptr
  );
  terrain->DrawWaterTerrain(
    moho::REN_GetGameTick(),
    moho::REN_GetSimDeltaSeconds(),
    mPrimaryTargetLocks[head],
    scaledReflection.color ? scaledReflection.color : mSecondaryTargetLocks[head]
  );
}

/**
 * Binds reflection render-target/depth lanes for the active head slot and,
 * when enabled, renders reflection meshes through `MeshRenderer`.
 */
void moho::WRenViewport::RenderReflections()
{
  if (!moho::ren_Water) {
    return;
  }

  moho::CD3DDevice* const colorDevice = moho::D3D_GetDevice();
  moho::CD3DDevice* const targetDevice = moho::D3D_GetDevice();
  const std::size_t reflectionIndex = static_cast<std::size_t>(mHead);
  // FAF: the Water Quality level may give the reflection pass a target of its own, smaller or larger than the screen
  // (docs/graphics/WATER_SIMULATION.md).
  const moho::water::ReflectionTarget scaledReflection = moho::water::AcquireReflectionTarget(
    mHead,
    targetDevice->GetHeadWidth(static_cast<unsigned int>(mHead)),
    targetDevice->GetHeadHeight(static_cast<unsigned int>(mHead))
  );
  targetDevice->SetRenderTarget1(
    scaledReflection.color ? static_cast<moho::ID3DRenderTarget*>(scaledReflection.color.get())
                           : static_cast<moho::ID3DRenderTarget*>(mSecondaryTargetLocks[reflectionIndex].get()),
    scaledReflection.depth ? static_cast<moho::ID3DDepthStencil*>(scaledReflection.depth.get())
                           : static_cast<moho::ID3DDepthStencil*>(mDepthStencilLocks[reflectionIndex].get()),
    true,
    0,
    1.0f,
    0
  );

  // TEMPORARY: SCFA_NO_REFLECTION=1 skips the mirrored mesh pass (black-wedge
  // triage). Also report, once, whether the reflection target actually exists:
  // a null target here would leave the back buffer bound and paint the
  // mirrored meshes straight onto the scene.
  static const bool sReflectionDisabled = [] {
    std::size_t length = 0u;
    char value[8] = {};
    return ::getenv_s(&length, value, sizeof(value), SCFA_ENV("NO_REFLECTION")) == 0 && length != 0u && value[0] == '1';
  }();
  {
    static int sReflBudget = 0;
    if (sReflBudget < 2) {
      ++sReflBudget;
      char probe[160];
      (void)std::snprintf(
        probe,
        sizeof(probe),
        "[REFLDIAG] head=%d rt=%p ds=%p ren_Reflection=%d\n",
        static_cast<int>(reflectionIndex),
        static_cast<const void*>(mSecondaryTargetLocks[reflectionIndex].get()),
        static_cast<const void*>(mDepthStencilLocks[reflectionIndex].get()),
        moho::ren_Reflection ? 1 : 0
      );
      ::OutputDebugStringA(probe);
    }
  }
  if (!moho::ren_Reflection || sReflectionDisabled) {
    RenderWaterBodyReflection(false);
    return;
  }
  if (scaledReflection.color) {
    // the local screen rectangle in the pixels of the resized target
    moho::math::Vector2i scaledPos{
      static_cast<int>(static_cast<float>(mScreenPos.x) * scaledReflection.scale),
      static_cast<int>(static_cast<float>(mScreenPos.y) * scaledReflection.scale)
    };
    moho::math::Vector2i scaledSize{
      std::max(
        1,
        std::min(
          static_cast<int>(static_cast<float>(mScreenSize.x) * scaledReflection.scale),
          scaledReflection.width - scaledPos.x
        )
      ),
      std::max(
        1,
        std::min(
          static_cast<int>(static_cast<float>(mScreenSize.y) * scaledReflection.scale),
          scaledReflection.height - scaledPos.y
        )
      )
    };
    targetDevice->SetViewport(&scaledPos, &scaledSize, 0.0f, 1.0f);
  } else {
    SetViewportToLocalScreen();
  }
  colorDevice->SetColorWriteState(true, true);

  moho::MeshRenderer* const renderer = moho::MeshRenderer::GetInstance();
  renderer->Render(2, *mCam, nullptr, renderer->meshes);

  RenderWaterBodyReflection(true);
}

namespace
{
  /// Added in our engine implementation (water bodies): a head's lake reflection and the cleared target
  /// other lakes sample.
  struct SWaterBodyReflection
  {
    std::shared_ptr<moho::CD3DRenderTarget> body;
    std::shared_ptr<moho::CD3DRenderTarget> empty;
    std::shared_ptr<moho::CD3DDepthStencil> emptyDepth;
    int width = 0;
    int height = 0;
  };
  std::array<SWaterBodyReflection, 2> sWaterBodyReflections;

  /**
   * The wet body most seen through a 5 x 5 grid of view rays, ties to the one nearer the
   * centre; 0 when the rays see none.
   */
  [[nodiscard]] std::uint8_t MostVisibleWaterBody(
    const moho::GeomCamera3& camera,
    const moho::STIMap& map
  )
  {
    const moho::CWaterBodies& bodies = *map.mWaterBodies;
    std::array<std::int32_t, 256> score{};
    for (std::int32_t row = 0; row < 5; ++row) {
      for (std::int32_t column = 0; column < 5; ++column) {
        const moho::math::Vector2f point{
          0.1f + 0.2f * static_cast<float>(column), 0.1f + 0.2f * static_cast<float>(row)
        };
        const moho::GeomLine3 ray = camera.Unproject(point, 0.0f, 1.0f, 0.0f, 1.0f);
        const moho::math::Vector3f hit = map.SurfaceIntersection(ray, nullptr);
        if (!moho::math::Vector3f::IsntNaN(hit)) {
          continue;
        }
        const std::uint8_t number =
          bodies.BodyOfCell(static_cast<std::int32_t>(hit.x), static_cast<std::int32_t>(hit.z));
        // A river's sloped surface is no mirror plane: it reflects the sky, not units.
        if (number != 0u && !bodies.IsRiver(number) && bodies.Body(number).elevation != moho::kWaterBodyNoWater) {
          // 4 for each hit, plus 1 more the nearer the ray is to the centre (at most 2 away).
          score[number] += 4 + (2 - std::max(std::abs(row - 2), std::abs(column - 2)));
        }
      }
    }
    std::uint8_t best = 0u;
    for (std::size_t number = 1; number < score.size(); ++number) {
      if (score[number] > score[best]) {
        best = static_cast<std::uint8_t>(number);
      }
    }
    return score[best] > 0 ? best : 0u;
  }

  /// Whether a lake with water is among the bodies: a river's sloped surface is no mirror plane.
  [[nodiscard]] bool AnyWaterBodyMirrors(
    const moho::CWaterBodies& bodies
  )
  {
    for (std::size_t number = 1; number <= bodies.BodyCount(); ++number) {
      const auto body = static_cast<std::uint8_t>(number);
      if (!bodies.IsRiver(body) && bodies.Body(body).elevation != moho::kWaterBodyNoWater) {
        return true;
      }
    }
    return false;
  }
} // namespace

/**
 * The planar reflection is mirrored at the sea, so a lake at another level would show units mirrored at the sea. When
 * the map has bodies this renders the meshes once more, mirrored at the level of the lake the view sees most.
 */
void moho::WRenViewport::RenderWaterBodyReflection(
  const bool meshes
)
{
  const std::size_t head = static_cast<std::size_t>(mHead);
  moho::IWldTerrainRes* const terrainRes = moho::REN_GetTerrainRes();
  const moho::STIMap* const map = terrainRes != nullptr ? terrainRes->mMap : nullptr;
  if (map == nullptr || !map->HasWaterBodies() || head >= sWaterBodyReflections.size()) {
    moho::WaterBodySurfaces::SetBodyReflection(false, 0.0f, {}, {});
    return;
  }

  moho::CD3DDevice* const device = moho::D3D_GetDevice();
  SWaterBodyReflection& targets = sWaterBodyReflections[head];
  const bool mirrors = AnyWaterBodyMirrors(*map->mWaterBodies);
  const int width = device->GetHeadWidth(mHead);
  const int height = device->GetHeadHeight(mHead);
  moho::ID3DDeviceResources* const resources = device->GetResources();
  if (!targets.empty || !targets.emptyDepth) {
    resources->CreateRenderTarget(targets.empty, 4, 4, kViewportHeadTargetFormat);
    resources->CreateDepthStencil(targets.emptyDepth, 4, 4, kViewportHeadDepthStencilFormat);
  }
  if (mirrors && (!targets.body || targets.width != width || targets.height != height)) {
    targets.body.reset();
    resources->CreateRenderTarget(targets.body, width, height, kViewportHeadTargetFormat);
    targets.width = width;
    targets.height = height;
  }

  if (!targets.empty || !targets.emptyDepth || !mDepthStencilLocks[head]) {
    moho::WaterBodySurfaces::SetBodyReflection(false, 0.0f, {}, {});
    return;
  }
  device->SetRenderTarget1(targets.empty.get(), targets.emptyDepth.get(), true, 0, 1.0f, 0);

  const std::uint8_t body = meshes && mirrors ? MostVisibleWaterBody(*mCam, *map) : 0u;
  if (body == 0u || !targets.body) {
    moho::WaterBodySurfaces::SetBodyReflection(false, 0.0f, targets.body, targets.empty);
    return;
  }
  const float level = map->mWaterBodies->Body(body).elevation;
  device->SetRenderTarget1(targets.body.get(), mDepthStencilLocks[head].get(), true, 0, 1.0f, 0);
  SetViewportToLocalScreen();
  device->SetColorWriteState(true, true);
  moho::MESH_SetMirrorElevation(true, level);
  moho::MeshRenderer* const renderer = moho::MeshRenderer::GetInstance();
  renderer->Render(2, *mCam, nullptr, renderer->meshes);
  moho::MESH_SetMirrorElevation(false, 0.0f);
  moho::WaterBodySurfaces::SetBodyReflection(true, level, targets.body, targets.empty);
}

void moho::WRenViewport::ReleaseWaterBodyReflections()
{
  for (SWaterBodyReflection& targets : sWaterBodyReflections) {
    targets = SWaterBodyReflection{};
  }
  moho::WaterBodySurfaces::SetBodyReflection(false, 0.0f, {}, {});
}

/**
 * Applies this viewport's cached local-screen rectangle to the active D3D
 * device viewport state.
 */
void moho::WRenViewport::SetViewportToLocalScreen()
{
  moho::CD3DDevice* const device = moho::D3D_GetDevice();
  device->SetViewport(&mScreenPos, &mScreenSize, 0.0f, 1.0f);
}

/**
 * Refreshes full-head dimensions and local viewport lanes from the active camera's viewport matrix row when a camera is
 * present, else falls back to the full-head rectangle.
 */
void moho::WRenViewport::UpdateRenderViewportCoordinates()
{

  moho::CD3DDevice* const widthDevice = moho::D3D_GetDevice();
  const int headWidth = widthDevice->GetHeadWidth(static_cast<unsigned int>(mHead));
  moho::CD3DDevice* const heightDevice = moho::D3D_GetDevice();
  const int headHeight = heightDevice->GetHeadHeight(static_cast<unsigned int>(mHead));
  mFullScreen.x = headWidth;
  mFullScreen.y = headHeight;

  moho::GeomCamera3* const camera = mCam;
  if (camera != nullptr) {
    mScreenPos.x = static_cast<int>(camera->viewport.r[3].x);
    mScreenPos.y = static_cast<int>(camera->viewport.r[3].y);
    mScreenSize.x = static_cast<int>(camera->viewport.r[3].z);
    mScreenSize.y = static_cast<int>(camera->viewport.r[3].w);
    if (sActiveScaledWorld != nullptr && sActiveScaledWorld->active && sActiveScaledWorld->head == mHead) {
      // Added in our engine implementation (render scale): the world pass sees a smaller window - the view's rectangle
      // and the target size are scaled together.
      const scfa::gal::RenderScaleRect scaled =
        moho::REN_ScaledViewRect(*sActiveScaledWorld, mScreenPos.x, mScreenPos.y, mScreenSize.x, mScreenSize.y);
      mScreenPos.x = scaled.x;
      mScreenPos.y = scaled.y;
      mScreenSize.x = scaled.width;
      mScreenSize.y = scaled.height;
      mFullScreen.x = sActiveScaledWorld->width;
      mFullScreen.y = sActiveScaledWorld->height;
    }
    return;
  }

  mScreenSize.x = headWidth;
  mScreenSize.y = mFullScreen.y;
  mScreenPos.x = 0;
  mScreenPos.y = 0;
}
namespace
{
  [[nodiscard]] std::uint8_t ClampFogColorChannel(
    const float value
  ) noexcept
  {
    const int scaled = static_cast<int>(value * 255.0f);
    if (scaled <= 0) {
      return 0u;
    }
    if (scaled >= 255) {
      return 255u;
    }
    return static_cast<std::uint8_t>(scaled);
  }

  [[nodiscard]] std::uint32_t PackFogColorArgb255(
    const moho::SFogInfo& fogInfo
  ) noexcept
  {
    const std::uint32_t red = ClampFogColorChannel(fogInfo.mColorR);
    const std::uint32_t green = ClampFogColorChannel(fogInfo.mColorG);
    const std::uint32_t blue = ClampFogColorChannel(fogInfo.mColorB);
    return 0xFF000000u | (red << 16u) | (green << 8u) | blue;
  }
} // namespace

/**
 * Enables fog using active terrain fog lanes and one caller-provided distance
 * offset multiplier.
 */
void moho::WRenViewport::FogOn(
  const float offsetMultiplier
)
{
  const moho::SFogInfo& fogInfo = moho::REN_GetTerrainRes()->GetFogInfo();
  const float fogOffset = moho::fog_OffsetMultiplier * offsetMultiplier;
  scfa::gal::Device* const device = scfa::gal::Device::GetInstance();
  if (!moho::fog_DistanceFog) {
    device->SetFogState(false, nullptr, 0.0f, 1.0f, 0);
    // FAF: see below.
    moho::MeshRenderer::SetDistanceFog(false, nullptr, 0.0f, 1.0f, 0u);
    return;
  }

  const float fogStart = fogInfo.mStart + fogOffset;
  const float fogEnd = fogInfo.mEnd + fogOffset;
  const std::uint32_t fogColor = PackFogColorArgb255(fogInfo);
  device->SetFogState(true, &mCam->projection, fogStart, fogEnd, static_cast<int>(fogColor));

  // FAF: a mesh effect compiled with FAF_BONE_TEXTURE runs shader model 3
  // pixel shaders, which this fixed-function fog does not reach, so they fog
  // themselves with the same values.
  moho::MeshRenderer::SetDistanceFog(true, &mCam->projection, fogStart, fogEnd, fogColor);
}

/**
 * Disables fog on the active GAL D3D9 device with default depth range
 * (`0.0f..1.0f`) and zero fog color lanes.
 */
void moho::WRenViewport::FogOff()
{
  scfa::gal::Device* const device = scfa::gal::Device::GetInstance();
  device->SetFogState(false, nullptr, 0.0f, 1.0f, 0);

  // FAF: the shader model 3 mesh pixel shaders stop fogging too (see FogOn).
  moho::MeshRenderer::SetDistanceFog(false, nullptr, 0.0f, 1.0f, 0u);
}

/**
 * Binds the viewport's terrain-normal render target and viewport lanes, then
 * dispatches terrain-normal rendering when terrain debug rendering is enabled.
 */
void moho::WRenViewport::RenderTerrainNormals(
  TerrainCommon* const terrain
)
{
  // Guard is ren_Terrain. The caller checks both.
  if (!moho::ren_Terrain) {
    return;
  }

  moho::CD3DDevice* const device = moho::D3D_GetDevice();
  scfa::gal::Device* const d3dDevice = device->GetGalDevice();
  if (d3dDevice != nullptr) {
    (void)d3dDevice->ClearTextures();
  }

  // This pass fills the off-screen terrain-normal buffer, which
  // TransformTerrainNormals then samples as mSecondaryTargetLocks[head] for its
  // TCreateBasis pass - it must not draw into the head's backbuffer.
  const std::int32_t head = mHead;
  device->SetRenderTarget1(mSecondaryTargetLocks[head].get(), mDepthStencilLocks[head].get(), true, 0, 1.0f, 0);
  SetViewportToLocalScreen();

  // Slot 9 fills the buffer bound above (call through the terrain vtable). Low
  // fidelity keeps it an empty hook; medium and high walk the normal-map tiles.
  terrain->DrawTerrainNormal(moho::REN_GetGameTick(), moho::REN_GetSimDeltaSeconds());
}

/**
 * Builds and renders the terrain-normal basis frame (`TCreateBasis`) for the active head when terrain rendering is
 * enabled.
 */
void moho::WRenViewport::TransformTerrainNormals()
{
  if (!moho::ren_Terrain) {
    return;
  }

  moho::CD3DDevice* const device = moho::D3D_GetDevice();
  if (scfa::gal::Device* const d3dDevice = device->GetGalDevice(); d3dDevice != nullptr) {
    (void)d3dDevice->ClearTextures();
  }

  const std::int32_t head = mHead;
  device->SetRenderTarget1(mPrimaryTargetLocks[head].get(), mDepthStencilLocks[head].get(), false, 0, 1.0f, 0);

  int headWidth = device->GetHeadWidth(static_cast<unsigned int>(head));
  int headHeight = device->GetHeadHeight(static_cast<unsigned int>(head));
  if (
    sActiveScaledWorld != nullptr && sActiveScaledWorld->active && sActiveScaledWorld->swapped &&
    sActiveScaledWorld->head == head
  ) {
    // Added in our engine implementation (render scale): the lane this pass draws into is the scaled one. A quad of
    // the window's size would fill only the top-left part of it with the lower-left part of the normal buffer (zoomed
    // by 1 / scale), and the ground's lighting would sample the wrong normals.
    headWidth = sActiveScaledWorld->width;
    headHeight = sActiveScaledWorld->height;
  }
  mFrame.mName = "TCreateBasis";
  mFrame.InitTransformedVerts(static_cast<float>(headWidth), static_cast<float>(headHeight));
  mFrame.SetTexture(0u, mSecondaryTargetLocks[head]);
  mFrame.Render(headWidth, headHeight);
}

/**
 * Draws outbound/inbound bandwidth samples as two connected line strips.
 */
void moho::REN_DrawBandwidthUsageLinePair(
  CD3DPrimBatcher& primBatcher,
  const SBandwidthUsageSeries& series,
  const std::int32_t xOffset,
  const std::int32_t yBase,
  const float yScale,
  const std::uint32_t inboundColor,
  const std::uint32_t outboundColor
)
{
  const std::uint32_t sampleCount = series.SampleCount();
  if (sampleCount == 0u) {
    return;
  }

  CD3DPrimBatcher::Vertex previousOutbound{};
  CD3DPrimBatcher::Vertex previousInbound{};
  bool hasPrevious = false;

  for (std::uint32_t sampleIndex = 0; sampleIndex < sampleCount; ++sampleIndex) {
    const SBandwidthUsageSample& sample = series.samples[sampleIndex];
    const float x = static_cast<float>(xOffset + static_cast<std::int32_t>(sampleIndex));

    CD3DPrimBatcher::Vertex currentOutbound{};
    currentOutbound.mX = x;
    currentOutbound.mY = static_cast<float>(yBase) - (sample.outboundBytesPerSec * yScale);
    currentOutbound.mZ = 0.0f;
    currentOutbound.mColor = outboundColor;
    currentOutbound.mU = 0.0f;
    currentOutbound.mV = 0.0f;

    CD3DPrimBatcher::Vertex currentInbound{};
    currentInbound.mX = x;
    currentInbound.mY = static_cast<float>(yBase) - (sample.inboundBytesPerSec * yScale);
    currentInbound.mZ = 0.0f;
    currentInbound.mColor = inboundColor;
    currentInbound.mU = 0.0f;
    currentInbound.mV = 0.0f;

    if (hasPrevious) {
      primBatcher.DrawLine(previousOutbound, currentOutbound);
      primBatcher.DrawLine(previousInbound, currentInbound);
    }

    previousOutbound = currentOutbound;
    previousInbound = currentInbound;
    hasPrevious = true;
  }
}
