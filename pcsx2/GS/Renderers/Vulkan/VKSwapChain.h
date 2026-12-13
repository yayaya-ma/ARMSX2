// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "Config.h"
#include "GS/Renderers/Vulkan/GSTextureVK.h"

#include "common/WindowInfo.h"

#include <array>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

class VKSwapChain
{
public:
	// We don't actually need +1 semaphores, or, more than one really.
	// But, the validation layer gets cranky if we don't fence wait before the next image acquire.
	// So, add an additional semaphore to ensure that we're never acquiring before fence waiting.
	static constexpr u32 NUM_SEMAPHORES = 4; // Should be command buffers + 1

	~VKSwapChain();

	// Diagnostic counters for present/acquire timing, accumulated across all swapchains.
	// Surfaces WSI-layer stalls (e.g. slow present/acquire on tiler-class drivers).
	struct PresentStats
	{
		u64 acquire_count;
		double acquire_total_ms;
		double acquire_max_ms;
		u64 present_count;
		double present_total_ms;
		double present_max_ms;
		u64 suboptimal_count;
		u64 out_of_date_count;
	};
	static PresentStats GetPresentStats();
	static void ResetPresentStats();
	// Controls whether NoteAcquire/NotePresent record anything. Default off so
	// the normal present path pays only one atomic-load + branch per call;
	// diagnostic tools flip this on at startup.
	static void SetPresentStatsEnabled(bool enabled);
	static bool IsPresentStatsEnabled();
	static void NoteAcquire(double ms, VkResult res);
	static void NotePresent(double ms, VkResult res);

	// Creates a vulkan-renderable surface for the specified window handle.
	static VkSurfaceKHR CreateVulkanSurface(VkInstance instance, VkPhysicalDevice physical_device, WindowInfo* wi);

	// Destroys a previously-created surface.
	static void DestroyVulkanSurface(VkInstance instance, WindowInfo* wi, VkSurfaceKHR surface);

	// Create a new swap chain from a pre-existing surface. The swap chain owns the surface from here on,
	// and destroys it if creation fails, so the caller must not destroy it after this call.
	//
	// LSFG step 3w (two-layer split): requested_image_count, when non-zero,
	// is the exact image count to ask for (still clamped to the surface's
	// min/max), replacing both the present-mode base count and the
	// frame-generation extra-image logic; the generated-frame chain asks
	// for 3 so its pool matches the layer's drawable pool instead of
	// clamping to the FIFO base of 2. gen_layer_index marks the chain
	// as presenting into generated-frame CAMetalLayer index (N-layer
	// slice 1: -1 is the main chain, 0 is the step 3w layer, higher
	// indices are the x3/x4 layers), so surface recreation re-acquires
	// that layer (CocoaTools::CreateGenMetalLayer) instead of the game
	// view's. Both default to the historical behaviour, so existing
	// callers are unchanged.
	static std::unique_ptr<VKSwapChain> Create(const WindowInfo& wi, VkSurfaceKHR surface, VkPresentModeKHR present_mode,
		std::optional<bool> exclusive_fullscreen_control, u32 requested_image_count = 0,
		int gen_layer_index = -1);

	/// Returns the Vulkan present mode for a given vsync mode that is compatible with this device.
	static bool SelectPresentMode(VkSurfaceKHR surface, GSVSyncMode* vsync_mode, VkPresentModeKHR* present_mode);

	__fi VkSurfaceKHR GetSurface() const { return m_surface; }
	__fi VkSwapchainKHR GetSwapChain() const { return m_swap_chain; }
	__fi const VkSwapchainKHR* GetSwapChainPtr() const { return &m_swap_chain; }
	__fi const WindowInfo& GetWindowInfo() const { return m_window_info; }
	/// Window size in the orientation the window is laid out in. Layout code uses this.
	__fi u32 GetWidth() const { return m_window_info.surface_width; }
	__fi u32 GetHeight() const { return m_window_info.surface_height; }
	__fi float GetScale() const { return m_window_info.surface_scale; }

	/// Rotation the swap chain images are created with (their preTransform). When the surface
	/// reports a rotation, the images are rendered pre-rotated so the presentation engine does not
	/// have to rotate them: on Android that rotation is what forces SurfaceFlinger to compose the
	/// game layer on the GPU. Rot90/Rot270 images have the window's width and height swapped.
	__fi DisplayRotation GetPreRotation() const { return m_pre_rotation; }
	__fi u32 GetImageWidth() const { return m_image_width; }
	__fi u32 GetImageHeight() const { return m_image_height; }

	/// Whether the surface now asks for a different rotation than the swap chain was created with.
	/// Only meaningful after a VK_SUBOPTIMAL_KHR; it queries the surface.
	bool HasSurfaceRotationChanged() const;
	__fi u32 GetCurrentImageIndex() const { return m_current_image; }
	__fi const u32* GetCurrentImageIndexPtr() const { return &m_current_image; }
	__fi u32 GetImageCount() const { return static_cast<u32>(m_images.size()); }
	__fi VkPresentModeKHR GetPresentMode() const { return m_present_mode; }
	__fi const GSTextureVK* GetCurrentTexture() const { return m_images[m_current_image].get(); }
	__fi GSTextureVK* GetCurrentTexture() { return m_images[m_current_image].get(); }
	/// Image by index rather than "the current one". Frame generation acquires extra images to
	/// present the interpolated frames through, so it needs the one vkAcquireNextImageKHR handed
	/// back rather than whatever m_current_image happens to be.
	__fi VkImage GetImage(u32 index) const { return m_images[index]->GetImage(); }
	__fi GSTextureVK* GetTexture(u32 index) { return m_images[index].get(); }
	__fi VkSemaphore GetImageAvailableSemaphore() const
	{
		return m_semaphores[m_current_semaphore].available_semaphore;
	}
	__fi const VkSemaphore* GetImageAvailableSemaphorePtr() const
	{
		return &m_semaphores[m_current_semaphore].available_semaphore;
	}
	__fi VkSemaphore GetRenderingFinishedSemaphore() const
	{
		return m_semaphores[m_current_semaphore].rendering_finished_semaphore;
	}
	__fi const VkSemaphore* GetRenderingFinishedSemaphorePtr() const
	{
		return &m_semaphores[m_current_semaphore].rendering_finished_semaphore;
	}

	VkFormat GetTextureFormat() const;

	/// How many images may be acquired IN ADDITION to the one currently being presented.
	///
	/// Vulkan's limit is (imageCount - minImageCount + 1) held at once and the presented frame is
	/// already using one of those, so this is imageCount - minImageCount. Frame generation must
	/// not acquire more than this: doing so is undefined behaviour, not a recoverable error.
	__fi u32 GetExtraAcquirableImages() const { return m_extra_acquirable_images; }

	/// Whether this swap chain asked for frame generation's extra images when it was built
	/// (GSConfig.LsfgEnabled was on then). When it did and still has none to spare, the driver
	/// gave all it will, and rebuilding it again would not help.
	__fi bool IsSizedForFrameGeneration() const { return m_sized_for_frame_generation; }

	VkResult AcquireNextImage();
	void ReleaseCurrentImage();
	void ResetImageAcquireResult();

	/// Serialises vkAcquireNextImageKHR calls on this chain. Since LSFG step
	/// 3c, frame generation acquires its extra images from its worker thread
	/// while the GS thread acquires the next real image at the end of the
	/// same present, and the Vulkan call needs the swap chain externally
	/// synchronised. The lock covers only the call itself, never a wait on
	/// what it returns.
	std::mutex& AcquireMutex() { return m_acquire_mutex; }

	bool RecreateSurface(const WindowInfo& new_wi);
	bool ResizeSwapChain(u32 new_width = 0, u32 new_height = 0, float new_scale = 1.0f);

	// Change vsync enabled state. This may fail as it causes a swapchain recreation.
	bool SetPresentMode(VkPresentModeKHR present_mode);

	/// Rebuild at the current size with this present mode, even when the mode is unchanged (so the
	/// image count is chosen afresh). Same contract as ResizeSwapChain: no command buffer that is
	/// recording or in flight may reference the swap chain, so wait for the GPU first and never
	/// call this between acquiring an image and submitting the present.
	bool RebuildSwapChain(VkPresentModeKHR present_mode);

private:
	VKSwapChain(const WindowInfo& wi, VkSurfaceKHR surface, VkPresentModeKHR present_mode,
		std::optional<bool> exclusive_fullscreen_control, u32 requested_image_count = 0,
		int gen_layer_index = -1);

	static std::optional<VkSurfaceFormatKHR> SelectSurfaceFormat(VkSurfaceKHR surface);
	static bool SurfaceListsNoFormats(VkSurfaceKHR surface);

	bool CreateSwapChain();
	void DestroySwapChain();
	void DestroySwapChainImages();

	void DestroySurface();

	struct ImageSemaphores
	{
		VkSemaphore available_semaphore;
		VkSemaphore rendering_finished_semaphore;
	};

	WindowInfo m_window_info;

	VkSurfaceKHR m_surface = VK_NULL_HANDLE;
	VkSwapchainKHR m_swap_chain = VK_NULL_HANDLE;

	std::vector<std::unique_ptr<GSTextureVK>> m_images;
	u32 m_extra_acquirable_images = 0;
	bool m_sized_for_frame_generation = false;
	std::array<ImageSemaphores, NUM_SEMAPHORES> m_semaphores = {};

	u32 m_current_image = 0;
	u32 m_current_semaphore = 0;

	VkPresentModeKHR m_present_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;

	DisplayRotation m_surface_rotation = DisplayRotation::Rot0; // what the surface asked for at creation
	DisplayRotation m_pre_rotation = DisplayRotation::Rot0; // what the images were created with
	u32 m_image_width = 0;
	u32 m_image_height = 0;

	std::optional<VkResult> m_image_acquire_result;
	std::optional<bool> m_exclusive_fullscreen_control;

	// Step 3w: see Create(). Kept on the chain so every recreation path
	// (resize, present-mode change, surface recreation) re-asks for the
	// same image count and the same layer.
	u32 m_requested_image_count = 0;
	int m_gen_layer_index = -1;

	std::mutex m_acquire_mutex;
};
