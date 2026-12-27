// scfa-re: Supreme Commander: Forged Alliance engine reconstruction.
// Copyright (c) 2025-2026 Draiget and contributors. SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <utility>

namespace scfa::gal
{
  class Device;
  class GpuBuffer;
  class GpuProgram;
  class RenderTarget;
} // namespace scfa::gal

namespace moho
{
  class CD3DRenderTarget;
  class ID3DRenderTarget;

  extern int ren_Hdr;
  extern int ren_HdrCurve;
  extern float ren_HdrExposure;
  extern float ren_HdrKnee;
  extern int ren_HdrDebug;
  extern int ren_HdrUiExact;
  extern int ren_HdrAutoExposure;
  extern float ren_HdrAutoKey;
  extern float ren_HdrAutoMin;
  extern float ren_HdrAutoMax;
  extern float ren_HdrAutoSkipDark;
  extern float ren_HdrAutoSkipBright;
  extern float ren_HdrContrast;
  extern float ren_HdrSaturation;
  extern float ren_HdrBloom;

  /**
   * Added in our engine implementation (`ren_OutputDirect`): `target` takes the place of the head's colour target in
   * the device's `lock` while this lives. The next `CD3DDevice::SetRenderTarget2` binds it, and the one after binds the
   * head.
   */
  class HeadTargetSwap
  {
  public:
    HeadTargetSwap(
      std::shared_ptr<ID3DRenderTarget>& lock,
      std::shared_ptr<ID3DRenderTarget> target
    )
      : mLock(lock)
      , mHead(std::exchange(lock, std::move(target)))
    {}
    ~HeadTargetSwap()
    {
      mLock = std::move(mHead);
    }
    HeadTargetSwap(const HeadTargetSwap&) = delete;
    HeadTargetSwap& operator=(const HeadTargetSwap&) = delete;

  private:
    std::shared_ptr<ID3DRenderTarget>& mLock;
    std::shared_ptr<ID3DRenderTarget> mHead;
  };

  /**
   * Added in our engine implementation (`ren_Hdr`, issue #511): the first world view draws into a floating-point frame
   * (R16G16B16A16_FLOAT) instead of the 8-bit head, so light above white survives until one tone-map pass writes the
   * head. Direct3D 11, 12 and Vulkan (the backends whose gal programs have vertex pulling); off by default.
   *
   * Every world pass binds the head through the device's writer lock (`CD3DDevice::SetRenderTarget2`,
   * `GetWriterLock1`) and the water and effects read the view's frame copy (`WRenViewport::mPrimaryTargetLocks`).
   * `BeginView` swaps both for float targets of the size the lanes hold (the head's, or the render scale's smaller
   * ones while the world is drawn scaled), so those passes draw unchanged; `EndView` maps the float frame into
   * the head (or the scaled colour target) over the current viewport and puts both back. The post passes (TAA, FXAA,
   * sharpening, grading), the view's overlay, the bloom and the interface then run on the 8-bit head as before.
   */
  class HdrRenderer
  {
  public:
    [[nodiscard]] static HdrRenderer& Get();

    /**
     * Starts the float frame for one world view on `head`, whose frame copy is `frameCopy`: the float frame starts as a
     * copy of what the head holds, and is bound with the head's depth. The float frame is `targetWidth` x
     * `targetHeight`, the size of the targets in the head's lanes (the render scale's smaller ones while the world is
     * drawn scaled); 0 means the head's own size.
     */
    bool BeginView(int head, std::shared_ptr<CD3DRenderTarget>& frameCopy, int targetWidth = 0, int targetHeight = 0);

    /**
     * Maps the float frame into the head and restores the head and the frame copy. Does nothing if not begun. With
     * `intoFrameCopy` the picture goes into the view's own frame copy, for a pass that reads it there and writes the
     * head; whether it did.
     */
    bool EndView(bool intoFrameCopy = false);

    /** Restores the head and the frame copy without drawing, for a view whose frame is dropped by an error. */
    void DropView() noexcept;

    /**
     * Brackets an interface pass drawn in the world (range rings; playable boundary and `RenUI`): `BeginInterface`
     * copies the float frame into the head (free while the view runs; `EndView` overwrites it).
     */
    void BeginInterface();
    void EndInterface();

    /**
     * Cuts the interface's pixels (the mask's) to 1 again, from the frame as it is now. Called before the fog of war:
     * what the water added to a range ring may lie above 1, which the 8-bit head would have cut before the fog.
     */
    void CutInterface();

    /**
     * The map's outline for this view's exposure meter: its four corners in clip space (x, y, w each), in order round
     * the map, also those behind the camera; null meters the whole view. `settle` 0 to 1 brings the exposure to none,
     * for the strategic view. Called before `EndView`.
     */
    void SetMeterArea(const float* corners, float settle) noexcept;

    /** Whether the float frame is bound now (between `BeginView` and `EndView`): light above white is kept. */
    [[nodiscard]] bool InView() const noexcept
    {
      return mInView;
    }

    /** Whether `EndView` mapped a frame with a tone curve since the last call; asked once per head and frame. */
    [[nodiscard]] bool TakeMapped() noexcept
    {
      return std::exchange(mMapped, false);
    }

    /**
     * Ends a view that `BeginView` started when the scope is left by any path (`EndView` is idempotent). An error on
     * its way out only drops it: a draw could throw again, and a second error would end the program.
     */
    struct ViewScope
    {
      ~ViewScope()
      {
        if (std::uncaught_exceptions() > 0) {
          HdrRenderer::Get().DropView();
        } else {
          HdrRenderer::Get().EndView();
        }
      }
    };

    /** Whether `ren_Hdr` is on and the last device it was tried on could draw it. */
    [[nodiscard]] bool Runs() const noexcept;

    /** Whether a device can draw the world into a floating-point frame (`ren_Hdr`): asks only, and makes nothing. */
    [[nodiscard]] static bool DeviceCanDraw(scfa::gal::Device& device);

  private:
    [[nodiscard]] bool IsSupported();
    [[nodiscard]] bool EnsureTargets(int width, int height);
    /** Meters the float frame and eases the automatic exposure; whether `mExposure` holds it for this frame. */
    [[nodiscard]] bool
    MeterExposure(scfa::gal::RenderTarget* scene, scfa::gal::RenderTarget* mask, const float view[4], bool area);
    /** Spreads the float frame's light above white into the bloom levels; the largest one, or null without bloom. */
    [[nodiscard]] scfa::gal::RenderTarget* Bloom(scfa::gal::RenderTarget* scene);
    [[nodiscard]] bool EnsureBloomLevels();

    scfa::gal::Device* mDevice = nullptr;
    bool mSupported = false;
    std::shared_ptr<scfa::gal::GpuProgram> mProgram;
    std::shared_ptr<scfa::gal::GpuProgram> mMaskProgram;
    std::shared_ptr<scfa::gal::GpuProgram> mClampProgram;
    std::shared_ptr<scfa::gal::GpuProgram> mRecutProgram;
    std::shared_ptr<scfa::gal::GpuProgram> mClampDarkenProgram; // ren_HdrUiCut: the two above without a copy
    std::shared_ptr<scfa::gal::GpuProgram> mRecutDarkenProgram;
    std::shared_ptr<scfa::gal::GpuProgram> mMaskAddProgram;  // a later pass: strength added to red
    std::shared_ptr<scfa::gal::GpuProgram> mMaskCutProgram;  // a later pass: cut factors, red kept
    std::shared_ptr<scfa::gal::GpuProgram> mExposureProgram; // compute: the automatic exposure's meter
    // per head (0, 1), each metering its own view: one element, exposure, average, target, written
    std::shared_ptr<scfa::gal::GpuBuffer> mExposure[2];
    bool mExposureRestart[2] = {true, true};
    // SetMeterArea: the map's corners in normalized device coordinates, and whether they hold this view's
    float mMeterArea[12]{};
    bool mMeterAreaSet = false;
    float mMeterSettle = 0.0f;
    // ren_HdrBloom: halvings of the float frame, the light above white (WideBloomShader.h)
    static constexpr int kBloomLevels = 5;
    struct BloomLevel
    {
      std::shared_ptr<ID3DRenderTarget> target;
      int width = 0;
      int height = 0;
    };
    BloomLevel mBloomLevels[kBloomLevels];
    std::shared_ptr<scfa::gal::GpuProgram> mBloomDown;
    std::shared_ptr<scfa::gal::GpuProgram> mBloomHalve;
    std::shared_ptr<scfa::gal::GpuProgram> mBloomUp;
    std::chrono::steady_clock::time_point mExposureTime[2]{};
    int mWidth = 0;
    int mHeight = 0;
    // Outside a view: the float frame and the float frame copy. Inside one: the head's own lock and the view's
    // own frame copy, which `EndView` swaps back.
    std::shared_ptr<ID3DRenderTarget> mScene;
    std::shared_ptr<CD3DRenderTarget> mCopy;
    std::shared_ptr<CD3DRenderTarget>* mCopySlot = nullptr;
    std::shared_ptr<ID3DRenderTarget> mMask; // 8-bit, head-sized: the interface mask (red)
    bool mInterfaceBegun = false;
    std::uint32_t mInterfaceDraws = 0U; // the frame's draws when the interface pass began
    bool mMaskReady = false;            // this view's mask is written
    int mHead = -1;
    bool mInView = false;
    bool mMapped = false; // TakeMapped
  };
} // namespace moho
