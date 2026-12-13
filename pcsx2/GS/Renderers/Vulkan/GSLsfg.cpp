// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "GS/Renderers/Vulkan/GSLsfg.h"

#include "Config.h"
#include "GS/GS.h"

#include "common/CocoaTools.h"
#include "common/Console.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#include "common/Timer.h"

#include "fmt/format.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>

#ifdef ARMSX2_HAS_LSFG
#include "GS/Renderers/Vulkan/GSDeviceVK.h"
#include "GS/Renderers/Vulkan/GSTextureVK.h"
#include "GS/Renderers/Vulkan/VKSwapChain.h"

#include "imgui.h"

#include "GS/Renderers/Vulkan/FrameGen/FrameGen.h"
#include "GS/Renderers/Vulkan/FrameGen/LosslessDll.h"
#include "GS/Renderers/Vulkan/FrameGen/LsfgVkCompat.h"

#include "common/Timer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <optional>
#include <thread>
#include <vector>
#endif

namespace GSLsfg
{
	namespace
	{
		// Guards s_dll_path, s_dll_checked and s_dll_ok: SetDllPath() runs on the UI and the GS
		// thread, and GetUnavailableReason() reads from both.
		std::mutex s_dll_mutex;
		std::string s_dll_path;

		// Written once from the GS thread at device creation, read from the UI thread whenever
		// the settings screen asks why the row is greyed out. Atomic rather than mutex'd because
		// the UI only needs a recent value, never a synchronised one.
		std::atomic<bool> s_caps_known{false};
		std::atomic<bool> s_is_vulkan{false};
		std::atomic<bool> s_gpu_supported{false};

		// Sticky for the device: a device that failed to initialise once will fail the same way
		// every frame, and retrying inside the present path would turn one bad init into a
		// per-frame stall. A new device (another driver, a restarted renderer) clears it in
		// NoteRendererCapability.
		std::atomic<bool> s_init_failed{false};

		// The structural PE check reads the file, and GetUnavailableReason() runs once per frame
		// from EndPresent while the feature is on — so without this the GS thread did an
		// fopen/fread/fseek/fread/fclose on the present path every single frame. Cleared by
		// SetDllPath() on a path change, and by InvalidateDllVerdict() when the file itself was
		// rewritten under an unchanged path.
		bool s_dll_checked = false;
		bool s_dll_ok = false;
		// Bumped whenever the DLL path changes or the file is rewritten
		// under the same path, so Initialize's idempotent check cannot
		// keep running the previous DLL's shaders after a re-import.
		std::atomic<u32> s_dll_generation{0};
		u32 s_active_dll_generation = 0;

		// What the overlay reports. Written from the GS thread in the present path, read from
		// whichever thread draws the OSD, so both are atomic rather than mutex'd — a recent
		// value is all a status line needs.
		//
		// s_no_shaders separates "your DLL has no usable shader family" from every other way
		// initialisation can fail. Both are InitFailed to the settings screen, but they are
		// different problems: one is fixed by updating Lossless Scaling, the other is not.
		std::atomic<float> s_display_fps{0.0f};
		/// Set when the swap chain cannot spare an image for generated frames. Distinct from
		/// "failed": everything initialised, there is simply nowhere to put a generated frame.
		std::atomic<bool> s_no_headroom{false};
		std::atomic<bool> s_no_shaders{false};
		std::atomic<bool> s_fp16_active{false};
		/// Frame generation's own GPU time per frame, ms, averaged over a second; 0 when unmeasured.
		std::atomic<float> s_gpu_ms{0.0f};
		// Shown after "no shaders" on the overlay; set with s_no_shaders.
		std::mutex s_failure_mutex;
		std::string s_failure_reason;
	} // namespace

	void NoteRendererCapability(bool is_vulkan, bool gpu_supported)
	{
		s_is_vulkan.store(is_vulkan, std::memory_order_relaxed);
		s_gpu_supported.store(gpu_supported, std::memory_order_relaxed);
		// A new device gets a fresh attempt: the last failure may have been the old driver's.
		s_init_failed.store(false, std::memory_order_relaxed);
		s_no_shaders.store(false, std::memory_order_relaxed);
		{
			std::unique_lock failure_lock(s_failure_mutex);
			s_failure_reason.clear();
		}
		s_caps_known.store(true, std::memory_order_release);
	}

	void SetDllPath(std::string path)
	{
		std::unique_lock lock(s_dll_mutex);
		if (s_dll_path == path)
			return;
		s_dll_path = std::move(path);
		s_dll_checked = false;
		s_dll_generation.fetch_add(1, std::memory_order_relaxed);
		// A new DLL deserves a fresh attempt; the previous failure may have been this file.
		s_init_failed.store(false, std::memory_order_relaxed);
		s_no_shaders.store(false, std::memory_order_relaxed);
		std::unique_lock failure_lock(s_failure_mutex);
		s_failure_reason.clear();
	}

	void InvalidateDllVerdict()
	{
		std::unique_lock lock(s_dll_mutex);
		s_dll_checked = false;
		s_dll_generation.fetch_add(1, std::memory_order_relaxed);
	}

	// By value: a reference would outlive the lock.
	std::string GetDllPath()
	{
		std::unique_lock lock(s_dll_mutex);
		return s_dll_path;
	}

	bool LooksLikeLosslessDll(const std::string& path)
	{
		// Structural only: "MZ" at 0 and a PE signature where the DOS header points. The point
		// is to reject an obviously-wrong pick at import time — a .txt, a truncated download,
		// the wrong DLL — not to authenticate Lossless Scaling. A file that passes this and is
		// still not the real thing fails later with a missing-shader error, which is the
		// message the user needs anyway.
		auto fp = FileSystem::OpenManagedCFile(path.c_str(), "rb");
		if (!fp)
			return false;

		u8 dos[0x40] = {};
		if (std::fread(dos, sizeof(dos), 1, fp.get()) != 1 || dos[0] != 'M' || dos[1] != 'Z')
			return false;

		// e_lfanew at 0x3C is the offset of the PE header.
		const u32 pe_off = static_cast<u32>(dos[0x3C]) | (static_cast<u32>(dos[0x3D]) << 8) |
		                   (static_cast<u32>(dos[0x3E]) << 16) | (static_cast<u32>(dos[0x3F]) << 24);
		if (pe_off < sizeof(dos) || pe_off > (64u * 1024u * 1024u))
			return false;

		if (FileSystem::FSeek64(fp.get(), static_cast<s64>(pe_off), SEEK_SET) != 0)
			return false;
		u8 sig[4] = {};
		if (std::fread(sig, sizeof(sig), 1, fp.get()) != 1)
			return false;
		return sig[0] == 'P' && sig[1] == 'E' && sig[2] == 0 && sig[3] == 0;
	}

	Unavailable GetUnavailableReason()
	{
#ifndef ARMSX2_HAS_LSFG
		return Unavailable::NotCompiledIn;
#else
		// Before any renderer has come up there is nothing to ask, so the two hardware gates are
		// skipped rather than guessed. Reporting GpuUnsupported from a cold start would tell a
		// perfectly capable device it is not supported, purely because no game had booted yet.
		if (s_caps_known.load(std::memory_order_acquire))
		{
			// Vulkan only: the library shares images as AHardwareBuffers imported into its own
			// VkDevice, and there is no equivalent path for the GLES backend.
			if (!s_is_vulkan.load(std::memory_order_relaxed))
				return Unavailable::NotVulkan;
			// Adreno 7xx or newer, a 6xx on Turnip, or a Mali on malisx2; GSDeviceVK decides.
			if (!s_gpu_supported.load(std::memory_order_relaxed))
				return Unavailable::GpuUnsupported;
		}

		{
			std::unique_lock lock(s_dll_mutex);
			if (s_dll_path.empty())
				return Unavailable::NoDll;
			if (!s_dll_checked)
			{
				s_dll_ok = LooksLikeLosslessDll(s_dll_path);
				s_dll_checked = true;
			}
			if (!s_dll_ok)
				return Unavailable::DllUnreadable;
		}
		if (s_init_failed.load(std::memory_order_relaxed))
			return Unavailable::InitFailed;
		return Unavailable::Available;
#endif
	}

	bool IsAvailable() { return GetUnavailableReason() == Unavailable::Available; }

	const char* GetUnavailableReasonString()
	{
		switch (GetUnavailableReason())
		{
			case Unavailable::Available: return "available";
			case Unavailable::NotCompiledIn: return "not included in this build";
			case Unavailable::NotVulkan: return "requires the Vulkan renderer";
			case Unavailable::GpuUnsupported: return "requires an Adreno 7xx or newer GPU, an Adreno 6xx on Turnip, or a Mali GPU on malisx2";
			case Unavailable::NoDll: return "no Lossless.dll selected";
			case Unavailable::DllUnreadable: return "the selected file is not a readable DLL";
			case Unavailable::InitFailed: return "frame generation failed to start on this device";
			default: return "unavailable";
		}
	}

	float GetDisplayFPS() { return s_display_fps.load(std::memory_order_relaxed); }

	bool DiagnosticsEnabled() { return Log::GetMaxLevel() >= LOGLEVEL_DEV; }

	std::string GetStatusText()
	{
		// Nothing at all when the user has not asked for frame generation — an overlay line for a
		// feature nobody switched on is just clutter. Every OTHER state says something, including
		// the ones where nothing is wrong yet, because "on but silent" is indistinguishable from
		// "on and broken" and that is precisely the failure this exists to prevent.
		if (!GSConfig.LsfgEnabled)
			return {};

		switch (GetUnavailableReason())
		{
			case Unavailable::Available:
				break;
			case Unavailable::InitFailed:
				// Split out because the two have different fixes: "no shaders" means update
				// Lossless Scaling, "failed" means this device or driver refused.
				if (s_no_shaders.load(std::memory_order_relaxed))
				{
					std::unique_lock lock(s_failure_mutex);
					return s_failure_reason.empty() ? "LSFG: no shaders" : fmt::format("LSFG: no shaders ({})", s_failure_reason);
				}
				return "LSFG: failed";
			default:
				return "LSFG: unavailable";
		}

		if (s_no_headroom.load(std::memory_order_relaxed))
			return "LSFG: no display headroom";

		// Available but no window has closed yet: bring-up, or the first second of a session.
		const float fps = s_display_fps.load(std::memory_order_relaxed);
		if (fps <= 0.0f)
			return "LSFG: starting";
		// e.g. "LSFG: 60.00 fp16 · 1.23 ms"; fp16 and the GPU time appear only when known.
		std::string text = fmt::format("LSFG: {:.2f}", fps);
		if (s_fp16_active.load(std::memory_order_relaxed))
			text += " fp16";
		if (const float gpu_ms = s_gpu_ms.load(std::memory_order_relaxed); gpu_ms > 0.0f)
			text += fmt::format(" \u00b7 {:.2f} ms", gpu_ms);
		return text;
	}

	bool StatusIsProblem()
	{
		return GSConfig.LsfgEnabled &&
			   (GetUnavailableReason() != Unavailable::Available || s_no_headroom.load(std::memory_order_relaxed));
	}

	bool SwapChainNeedsRebuild(
		VkPresentModeKHR present_mode, u32 extra_acquirable_images, bool sized_for_frame_generation)
	{
		// FIFO_RELAXED is what SelectPresentMode picks for the FIFO that frame generation forces,
		// where the surface has it. It queues like FIFO, so generated frames are displayed, and a
		// rebuild would only pick it again.
		const bool queues = (present_mode == VK_PRESENT_MODE_FIFO_KHR || present_mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR);
		return !queues || (extra_acquirable_images == 0 && !sized_for_frame_generation);
	}
} // namespace GSLsfg

#ifndef ARMSX2_HAS_LSFG

// Play flavour, or a build whose fetch produced no library. The state queries above still work
// (and always answer NotCompiledIn), so only the parts that would need the library are stubbed.
namespace GSLsfg
{
	bool Initialize(VKSwapChain*, VKSwapChain* const*, size_t, u32) { return false; }
	void Shutdown() {}
	void WaitForPendingJob() {}
	void WaitForPendingJobBeforeSubmit() {}
	bool ShouldDeferPresentSubmit(VKSwapChain*, bool) { return false; }
	void NoteDeferredGsSubmit(const DeferredGsSubmit&) {}
	bool TakePendingDeferredGsSubmit(DeferredGsSubmit*) { return false; }
	void WaitForDeferredJob() {}
	void DrainPresenterForSwapChainTeardown() {}
	bool IsActive() { return false; }
	u32 GetMultiplier() { return 1; }
	bool PresentWithGeneration(VkQueue, VKSwapChain*, VkSemaphore, bool) { return false; }
	void DiagNoteCallerTimes(double, double, double, double) {}
	void DiagNoteBeginPresent(double, double, double) {}
	void DiagNoteSubmitPresent(double, double) {}
	void DiagNoteGsSubmit(double, double) {}
	void DiagNoteGsAcquire(double) {}
	void DiagNoteBlock(u32, double) {}
	void DiagNotePresentSubmitShape(u32, u32) {}
	void DiagNoteFenceWait(double, double) {}
	void DiagNoteImageAcquired() {}
	std::mutex& GetGraphicsQueueSubmitMutex()
	{
		static std::mutex mutex;
		return mutex;
	}
	void CaptureGameFrame(VkCommandBuffer, const GameFrame*) {}
} // namespace GSLsfg

#else

namespace GSLsfg
{
	namespace
	{
		// --- state ----------------------------------------------------------------------------
		// Frame generation now runs as ordinary compute on the emulator's OWN device (ported from
		// Eden, PR #4263). The previous implementation drove a separate library on a second
		// VkDevice and shared images through AHardwareBuffer, which forced a full device idle
		// twice per frame because Android offers no cross-device semaphore. None of that is here.
		std::optional<Vulkan::Device> s_device;
		std::optional<Vulkan::MemoryAllocator> s_allocator;
		std::optional<Vulkan::FrameGen> s_frame_gen;

		bool s_active = false;
		u32 s_multiplier = 1;
		// Step 3w (two-layer split): the generated-frame swap chain
		// Initialize accepted, or nullptr for the single-chain path.
		// Owned by GSDeviceVK; set only on a full Initialize, cleared
		// by Shutdown, and read by the job (destination chain) and the
		// wrapper (pacer capacity). Every path that destroys it drains
		// the job and presenter first, and a recreated chain arrives
		// through Initialize again — a changed pointer is a changed
		// configuration there, never a silent swap under a running job.
		// N-layer slice 1: an array by generated-layer index plus the
		// adopted count. Slice 2 adopts multiplier - 1 chains (one
		// per generated frame, in display order) at any multiplier;
		// adoption is all-or-nothing — a partial set is never stored,
		// so count is either multiplier - 1 or 0.
		std::array<VKSwapChain*, MAX_GEN_LAYERS> s_gen_swap_chains = {};
		size_t s_gen_swap_chain_count = 0;

		// The adopted generated chain for layer index, or nullptr when
		// the split is not in effect for that layer.
		VKSwapChain* AdoptedGenChain(size_t index)
		{
			return index < s_gen_swap_chain_count ? s_gen_swap_chains[index] : nullptr;
		}
		u8 s_flow_scale_percent = 100;
		bool s_performance_requested = false;
		bool s_fp16_requested = false;
		VkExtent2D s_extent = {};
		VkFormat s_format = VK_FORMAT_UNDEFINED;
		VkDevice s_vk_device = VK_NULL_HANDLE;

		// N-layer slice 2: is the layer split in effect right now?
		// Adoption (Initialize) already required multiplier - 1 chains
		// with matching geometry and format; the geometry is re-checked
		// here because a resize recovery can rebuild the main chain
		// between Initialize and the job/gate that asks. Callers treat
		// false as the single-chain path for this frame.
		bool SplitAdopted()
		{
			if (s_gen_swap_chain_count == 0 || s_gen_swap_chain_count != s_multiplier - 1)
				return false;
			for (size_t i = 0; i < s_gen_swap_chain_count; i++)
			{
				VKSwapChain* const chain = s_gen_swap_chains[i];
				if (!chain || chain->GetImageWidth() != s_extent.width ||
					chain->GetImageHeight() != s_extent.height)
					return false;
			}
			return true;
		}

		/// Interpolated frames are generated into images WE own, then copied into the acquired
		/// swap chain image.
		///
		/// ★ The obvious shortcut — dispatch straight into the swap chain image through a storage
		/// view — is what crashed Turnip inside vkQueueSubmit, while the stock Qualcomm driver
		/// tolerated it. A WSI image is not an ordinary image: on Adreno it is typically
		/// UBWC-compressed, and a driver can advertise STORAGE_IMAGE on the format while its
		/// swap chain images cannot actually serve as storage targets. Recording succeeded and
		/// the fault only appeared when the driver walked the command stream at submit.
		///
		/// Neither Eden nor the previous implementation did that. Eden generates into its own
		/// frame pool and blits; the old AHardwareBuffer path generated into its own images and
		/// copied. This does the same, which costs one image copy per generated frame — the same
		/// copy the old path already paid — and in exchange asks nothing unusual of the WSI.
		struct GenImage
		{
			Vulkan::vk::Image image;
			VkImageView view = VK_NULL_HANDLE;
		};
		std::vector<GenImage> s_gen_images;

		/// The game's own frame (CaptureGameFrame) is copied into s_capture. It is screen-sized so it
		/// is never replaced when the game's resolution changes; the copy uses its top-left
		/// s_capture_extent, which follows the biggest frame seen so a game switching resolution
		/// doesn't rebuild the passes each time. A smaller frame is stretched to it and the present
		/// stretches it back. s_captured says this frame's copy is recorded, with s_draw_rect and
		/// s_draw_linear giving how the present drew the frame, for PresentWithGeneration to repeat.
		GenImage s_capture;
		VkExtent2D s_capture_extent = {};
		VkExtent2D s_peak_game = {};
		bool s_captured = false;
		float s_draw_rect[4] = {};
		bool s_draw_linear = false;

		/// Per-frame resources, ring-buffered.
		///
		/// ★ A SINGLE command buffer here is undefined behaviour, and it is what crashed the
		/// driver at vkQueueSubmit on the first frame that actually generated. Resetting a
		/// command buffer while it is still executing, and resubmitting one that is still
		/// pending, are both illegal — as is signalling a binary semaphore that the previous
		/// present has not consumed yet.
		///
		/// The old AHardwareBuffer implementation had exactly the same single-slot arrangement
		/// and got away with it, because it called vkQueueWaitIdle twice per frame. Removing
		/// those idles is the entire point of this port, and it also removed the accidental
		/// serialisation that made reuse safe. So the synchronisation has to be explicit now:
		/// one slot per swap chain image, each with its own fence, and a slot is not touched
		/// until its fence says the GPU is finished with it.
		/// One ImGui draw of this frame's overlay, prepared once (PrepareOverlay) and recorded onto
		/// each generated frame (DrawOverlay).
		struct OverlayDraw
		{
			VkRect2D scissor;
			VkImageView view; ///< pushed, when the device pushes descriptors
			VkImageLayout layout;
			VkDescriptorSet set; ///< bound, when it doesn't
			u32 index_count;
			u32 first_index;
			s32 vertex_offset;
		};
		struct FrameSlot
		{
			VkCommandBuffer cmd = VK_NULL_HANDLE;
			VkFence fence = VK_NULL_HANDLE;
			/// ★ A FENCE, not a semaphore, for the extra acquires.
			///
			/// Waiting on an acquire semaphore inside our submit is the one thing that
			/// distinguishes a generating frame (waits=2) from a working one (waits=1), and it is
			/// where Turnip segfaults — after the storage-view theory was disproved by generating
			/// into our own images and copying, which changed nothing. Acquiring with a fence and
			/// blocking on it before the submit removes that wait, at the cost of a short CPU
			/// stall per generated frame. That is still far cheaper than the two full device
			/// idles per frame the old implementation paid.
			std::array<VkFence, VideoCore::FrameGen::MAX_GENERATIONS> acquire_fences = {};
			std::array<VkSemaphore, VideoCore::FrameGen::MAX_GENERATIONS + 1> done_sems = {};
			bool submitted = false; ///< false until the fence has ever been signalled
			bool timed = false; ///< its timestamps were written by the last submit, to be read
			/// This frame's ImGui overlay, copied for drawing onto its generated frames: the GS
			/// reclaims its own copy when ITS frame is done, which can be before this slot is.
			Vulkan::vk::Buffer overlay_vertices;
			Vulkan::vk::Buffer overlay_indices;
			VkDeviceSize overlay_vertex_bytes = 0;
			VkDeviceSize overlay_index_bytes = 0;
			/// Descriptor sets for the overlay's textures, when the device does not push them.
			VkDescriptorPool overlay_pool = VK_NULL_HANDLE;
			/// This frame's ImGui overlay draws, prepared once on the GS thread (PrepareOverlay)
			/// and recorded onto each generated frame (DrawOverlay). Per slot (step 3a): the
			/// worker reads only this slot's draws, never ImGui state the GS thread is drawing
			/// into, and a slot's draws are only rewritten once its fence has signalled.
			std::vector<OverlayDraw> overlay_draws;
		};
		std::vector<FrameSlot> s_slots;
		VkCommandPool s_cmd_pool = VK_NULL_HANDLE;
		/// The GS's non-clearing render pass for swap chain images, which its ImGui pipeline and the
		/// images' framebuffers were made with. Used to draw the overlay onto generated frames. The GS owns it.
		VkRenderPass s_overlay_pass = VK_NULL_HANDLE;
		/// Descriptor sets per slot for the overlay's textures, one per texture change between draws.
		/// The OSD is one font texture; running out only makes that frame use the finished screen.
		constexpr u32 kOverlaySets = 256;
		/// What frame generation last ran on, for the log: the game's image, or the finished screen.
		VkExtent2D s_last_run_extent = {};
		bool s_last_run_game = false;
		/// LSFG's own GPU time: a timestamp at each end of a frame's command buffer, read back once
		/// the slot's fence has signalled so it never waits on the GPU. Averaged over the display-rate
		/// window.
		VkQueryPool s_query_pool = VK_NULL_HANDLE;
		double s_ns_per_tick = 0.0;
		u64 s_tick_mask = 0;
		double s_gpu_ns_sum = 0.0;
		u32 s_gpu_samples = 0;
		u32 s_gpu_log_windows = 0;

		u64 s_frame_index = 0;

		bool s_pace_gate_logged = false; // one-time diagnostic of the pacing gate below
		// The VK_GOOGLE_display_timing pacing machinery that used to live here is
		// gone: MoltenVK on iOS does not expose the extension (measured on device),
		// so desiredPresentTime could never take effect. The decoupled presenter
		// paces by display availability instead. ResetPacing stays as the hook the
		// shutdown path calls.
		void ResetPacing() {}

		// The one-second display-rate window. Reset with everything else in Shutdown so a stale
		// number cannot outlive the session it came from.
		u64 s_fps_window_start = 0;
		u32 s_fps_real = 0;
		u32 s_fps_generated = 0;

		// Present-path diagnostics, published with the GPU line below: which
		// gate, if any, is eating the generated frames on this device.
		u32 s_diag_frames = 0;       // PresentWithGeneration calls with content
		u32 s_diag_no_content = 0;   // declined: frame had no new content
		u32 s_diag_other = 0;        // declined: extent, empty images, slot timeout
		u32 s_diag_pacer_zero = 0;   // pacer issued no generations
		u32 s_diag_no_available = 0; // pacer wanted some, chain had none ready
		u32 s_diag_acquire_fail = 0; // wanted some, first swap-chain acquire failed
		int s_diag_last_acquire = 0; // VkResult of that acquire
		u32 s_diag_presented = 0;    // generated frames actually presented
		// N-layer slice 2: generated presents per adopted layer index,
		// printed on the [LSFG nlayer] dev line below (slice 4 moved
		// the periodic lines behind Verbose Logging).
		std::array<u32, MAX_GEN_LAYERS> s_diag_gen_presented = {};
		u64 s_diag_slotwait_ns = 0;  // GS thread: waiting for this frame's slot fence
		u64 s_diag_genloop_ns = 0;   // GS thread: acquire + generate + copy loop
		std::atomic<u64> s_diag_enqwait_ns{0}; // GS + worker: presenter queue backpressure (EnqueuePresent runs on both)
		std::atomic<u64> s_diag_pres_ns{0}; // presenter thread: inside vkQueuePresentKHR
		u64 s_prev_acq_count = 0;    // VKSwapChain acquire stats at the previous window
		double s_prev_acq_total_ms = 0.0;
		std::atomic<u64> s_diag_submit_ns{0}; // caller: vkQueueSubmit of the render work
		std::atomic<u64> s_diag_pwg_ns{0};    // caller: PresentWithGeneration (gate + post since step 3c)
		std::atomic<u64> s_diag_cacq_ns{0};   // caller: the pre-acquire after the present
		std::atomic<u64> s_diag_fence_ns{0};  // caller: command-buffer fence waits
		std::atomic<u64> s_diag_pres_max_ns{0}; // presenter thread: longest single vkQueuePresentKHR
		// Step 3e: the segments the older lines could not see. The job and
		// gacq counters are written by the step worker only (like the waits
		// above); the path counters are written by the GS thread through
		// the DiagNote functions further down.
		u64 s_diag_job_ns = 0;      // step worker: post-to-completion latency, total
		u64 s_diag_job_max_ns = 0;  // step worker: post-to-completion latency, longest
		u32 s_diag_job_count = 0;   // step worker: jobs completed in the window
		u64 s_diag_gacq_ns = 0;     // step worker: generation acquire stalls, total
		u64 s_diag_gacq_max_ns = 0; // step worker: generation acquire stalls, longest
		std::atomic<u64> s_diag_begin_ns{0};    // GS thread: DoBeginPresent, UFG to pass begin
		std::atomic<u64> s_diag_ufg_ns{0};      // GS thread: the UpdateFrameGeneration call
		std::atomic<u64> s_diag_bacq_ns{0};     // GS thread: DoBeginPresent's acquire sequence
		std::atomic<u64> s_diag_rec_ns{0};      // GS thread: composition recording interval
		std::atomic<u64> s_diag_submitfn_ns{0}; // GS thread: SubmitCommandBuffer, the whole call
		// Step 3i: why the pacer answers what it answers. pacer0 above says
		// THAT it refused; these say which of Plan()'s branches refused.
		// Written on the GS thread at post time, where WantedGenerations is
		// called (see NotePacerDiag); published and reset with the rest in
		// NoteFramesDisplayed. The w* counters bucket the generations the
		// pacer returned (0 / 1 / 2 / 3+); the z* counters split the zeros
		// by branch; raw / sm are the raw and smoothed intervals (ms) of
		// the calls that had one, as min / avg / max.
		u32 s_diag_pacer_calls = 0;
		u32 s_diag_pacer_want[4] = {};
		u32 s_diag_pacer_z_ceiling = 0; // capacity / settings allowed nothing
		u32 s_diag_pacer_z_first = 0;   // no previous frame to measure against
		u32 s_diag_pacer_z_nonpos = 0;  // interval <= 0; stabilising
		u32 s_diag_pacer_z_slow = 0;    // interval > 100 ms; stabilising
		u32 s_diag_pacer_z_burst = 0;   // interval far inside the smoothed one
		u32 s_diag_pacer_z_stab = 0;    // inside a stabilisation window
		u32 s_diag_pacer_z_eexit = 0;   // Step 3j: stabilisation windows released early. An event count, not a zero reason: the releasing call goes on to return generations, so this is NOT part of the w0 sum
		u32 s_diag_pacer_z_unavail = 0; // FrameGen unavailable; pacer never asked
		u32 s_diag_pacer_z_fixed = 0;   // fixed-multiplier path, limit was zero
		u32 s_diag_pacer_z_target = 0;  // target-rate path zeros (budget + credit)
		u32 s_diag_pacer_raw_n = 0;
		double s_diag_pacer_raw_sum_ms = 0.0;
		float s_diag_pacer_raw_min_ms = 0.0f;
		float s_diag_pacer_raw_max_ms = 0.0f;
		double s_diag_pacer_sm_sum_ms = 0.0;
		float s_diag_pacer_sm_min_ms = 0.0f;
		float s_diag_pacer_sm_max_ms = 0.0f;
		float s_diag_pacer_target = 0.0f; // target rate of the window's last call
		u32 s_diag_pacer_ceiling = 0;     // ceiling of the window's last call
		u32 s_diag_pacer_limit = 0;       // limit in force at the window's last call

		// Step 3k: where the ~1 s blocks live. Step 3j released the
		// pacer lockout (zstab 258-325 -> 20, w1 back to ~40% of calls)
		// and production collapsed instead: frames ~350 -> 50-60 per
		// 10 s window, the caller submit total covering essentially the
		// whole window, raw intervals averaging ~200 ms with a ~1027 ms
		// max and zslow=10 — a ~1 s block inside the GS thread's submit
		// about once per five frames. The audit found no 1 s timeout in
		// our own waits (DrainPresenter 100 ms, slot fence 200 ms,
		// generation acquire + fence 50+50 ms, GS acquire 2 s but
		// measured ~0.02 ms, the gate / enqueue / fence waits all
		// totalling ~0 in the same windows), and the worker's job max
		// stayed ~15 ms, so the mutex holder cannot explain it either:
		// the block is inside vkQueueSubmit itself, or in a wait the
		// totals hide. This block of counters splits every candidate
		// the older lines summed together — GS submit lock vs call,
		// worker submit lock vs call, recording max, presenter present
		// count and present-to-present interval, GS acquire max — and
		// keeps the start time of every >50 ms event so the blocks line
		// can show whether they sit on a 1 s grid, follow present
		// bursts, or march with the frame count. Measurement only.
		std::atomic<u64> s_diag_gs_lock_ns{0};    // GS thread: submit mutex wait, total
		std::atomic<u64> s_diag_gs_lock_max_ns{0};
		std::atomic<u64> s_diag_gs_call_ns{0};    // GS thread: inside vkQueueSubmit, total
		std::atomic<u64> s_diag_gs_call_max_ns{0};
		std::atomic<u32> s_diag_gs_submit_n{0};
		std::atomic<u32> s_diag_gs_call_big{0};   // GS submits whose call alone exceeded 50 ms
		std::atomic<u64> s_diag_w_lock_ns{0};     // worker: submit mutex wait, total
		std::atomic<u64> s_diag_w_lock_max_ns{0};
		std::atomic<u64> s_diag_w_call_ns{0};     // worker: inside vkQueueSubmit, total
		std::atomic<u64> s_diag_w_call_max_ns{0};
		std::atomic<u32> s_diag_w_submit_n{0};
		std::atomic<u32> s_diag_w_call_big{0};
		std::atomic<u64> s_diag_rec_max_ns{0};    // GS thread: longest recording interval
		std::atomic<u64> s_diag_submitfn_max_ns{0};
		std::atomic<u32> s_diag_pres_n{0};        // presenter: presents issued
		std::atomic<u64> s_diag_pres_int_ns{0};   // presenter: present-start intervals, total
		std::atomic<u64> s_diag_pres_int_min_ns{0};
		std::atomic<u64> s_diag_pres_int_max_ns{0};
		std::atomic<u32> s_diag_pres_int_n{0};
		u64 s_diag_pres_last_start_ns = 0;        // presenter thread only
		std::atomic<u64> s_diag_gs_acq_ns{0};     // GS thread: pre-acquire, total
		std::atomic<u64> s_diag_gs_acq_max_ns{0};
		std::atomic<u32> s_diag_gs_acq_n{0};
		std::atomic<u64> s_diag_bacq_max_ns{0};   // GS thread: DoBeginPresent acquire, longest
		// Step 3l: the pre-submit backpressure wait (WaitForPendingJobBeforeSubmit
		// only — the post gate and teardown waits are not counted here, so
		// gate tot/max read as what the restored backpressure costs per frame).
		// Step 3n removed these with the job wait; step 3o restored both
		// after the job wait turned out load-bearing for safety (Build #51
		// crashed in MoltenVK's drawable handling without it).
		std::atomic<u64> s_diag_gate_ns{0};
		std::atomic<u64> s_diag_gate_max_ns{0};
		std::atomic<u32> s_diag_gate_n{0};
		// Step 3m: the presenter-queue drain added to the same gate,
		// after the job wait (WaitForPendingJobBeforeSubmit): how long
		// the GS thread spent waiting for every queued present to be
		// issued before its own present submit, and how often the
		// 100 ms bound gave up with presents still queued (tmo). tmo
		// must be 0 for the step's test to mean anything: only then
		// did the submit really run with an empty presenter queue.
		std::atomic<u64> s_diag_pdrain_ns{0};
		std::atomic<u64> s_diag_pdrain_max_ns{0};
		std::atomic<u32> s_diag_pdrain_n{0};
		std::atomic<u32> s_diag_pdrain_tmo{0};
		// Step 3u: gate passes that used the relaxed pdrain
		// predicate — exactly one present (the pacing one) still
		// outstanding when the gate let the GS thread through to
		// the acquire. The relaxation failed on device (Build
		// #58: ~1 s blocks back, wsub big=10 per window,
		// production ~6 fps) and was reverted to the strict
		// empty-and-not-busy predicate. Step 3x revives the
		// counter for the same relaxation under the step 3w
		// two-layer split, where each pool carries one present
		// per frame instead of two and the accounting differs
		// (see WaitForPendingJobBeforeSubmit): r1 ~= pdrain n
		// with pdrain tot ~= 0 is the signature that the gate
		// passes early every frame. Outside the two-layer
		// configuration the predicate stays strict and r1 must
		// read 0.
		std::atomic<u32> s_diag_pdrain_r1_n{0};
		// Step 3t: presenter pacing waits (PresenterLoop holding a
		// present back to the 120 Hz grid): how often it slept and
		// for how long, so the pacing cost can be read against the
	// pdrain growth and the wsub vending wait it is meant to buy
	// back. presint's minimum is the other half of the check: it
	// should sit at the pacing interval instead of ~0.
		// Step 3y sets the interval to 0, so pace n/tot must
		// read 0; a nonzero count means pacing crept back in.
		std::atomic<u64> s_diag_pace_ns{0};
		std::atomic<u64> s_diag_pace_max_ns{0};
		std::atomic<u32> s_diag_pace_n{0};

		// Step 3o: the 25 ms frame period, decomposed. Step 3m left
		// production at ~37-41 fps with the period split between the GS
		// submit call (~16.5 ms/frame) and the pre-submit gate wait
		// (~6-8 ms/frame), and step 3n proved the gate cannot simply be
		// removed (the concurrent job crashes MoltenVK's drawable
		// lifecycle). Before attacking either segment, this block
		// measures what each is made of:
		//   cb1/cb2/spinsig — the present submit's shape (command
		//     buffers carried; spin semaphore signalled).
		//   runway — job post to the next frame's gate entry: the GS
		//     production that overlaps the job (pre-acquire, fence
		//     wait, next frame's rendering, composition recording).
		//     runway + gate is the job's effective latency budget.
		//   imghold — real acquire to present-submit call start: how
		//     long the swap chain image (its drawable) is held before
		//     the submit materialises it.
		//   fence/fage — GS command-buffer fence waits (count, max)
		//     and the waited submission's age at wait start. Age at
		//     the ring depth with ~0 wait means the GPU keeps up and
		//     the submit call is CPU-side; a growing age with real
		//     waits means GPU-bound.
		//   pickup/jproc/genfence/jend/jenq — the job's own segments:
		//     post-to-worker-pickup, Process recording (slot wait to
		//     genloop), generation acquire fence waits (split out of
		//     genloop), genloop-end to command-buffer end, and submit
		//     end to job return (present enqueue). With slot, genloop,
		//     w lock and w call they should sum to the job latency.
		// GS-thread counters are atomic (noted through the DiagNote
		// functions); the job segments follow the job/gacq precedent
		// (worker-written, plain). Measurement only.
		std::atomic<u32> s_diag_cyc_cb1_n{0};
		std::atomic<u32> s_diag_cyc_cb2_n{0};
		std::atomic<u32> s_diag_cyc_spinsig_n{0};
		// Step 3r: merged submits (GS buffers riding the worker
		// submit). def ~= frames says the deferral is the steady
		// state; def << frames means most frames still pay two
		// submits and the period reading is not the merged one.
		std::atomic<u32> s_diag_cyc_deferred_n{0};
		std::atomic<u64> s_diag_cyc_runway_ns{0};
		std::atomic<u64> s_diag_cyc_runway_max_ns{0};
		std::atomic<u32> s_diag_cyc_runway_n{0};
		std::atomic<u64> s_diag_cyc_post_ns{0}; // GS thread: last job post (DiagNowNs clock, 0 = none)
		std::atomic<u64> s_diag_cyc_imghold_ns{0};
		std::atomic<u64> s_diag_cyc_imghold_max_ns{0};
		std::atomic<u32> s_diag_cyc_imghold_n{0};
		std::atomic<u64> s_diag_cyc_acq_ns{0}; // last real acquire stamp (DiagNowNs clock, 0 = none)
		std::atomic<u64> s_diag_cyc_fence_ns{0};
		std::atomic<u64> s_diag_cyc_fence_max_ns{0};
		std::atomic<u32> s_diag_cyc_fence_n{0};
		std::atomic<u64> s_diag_cyc_fage_ns{0};
		std::atomic<u64> s_diag_cyc_fage_max_ns{0};
		std::atomic<u32> s_diag_cyc_fage_n{0};
		u64 s_diag_cyc_pickup_ns = 0;   // step worker: post to pickup, total
		u64 s_diag_cyc_pickup_max_ns = 0;
		u64 s_diag_cyc_jproc_ns = 0;    // step worker: Process recording segment, total
		u64 s_diag_cyc_genfence_ns = 0; // step worker: generation acquire fence waits, total
		u64 s_diag_cyc_genfence_max_ns = 0;
		u64 s_diag_cyc_jend_ns = 0;     // step worker: genloop end to command-buffer end, total
		u64 s_diag_cyc_jenq_ns = 0;     // step worker: submit end to job return, total

		// One >50 ms event. kind: 0 gs-call, 1 gs-lock, 2 w-call,
		// 3 w-lock, 4 present, 5 gs-acquire, 6 gen-acquire, 7 gs-fence,
		// 8 gs-spin, 9 slot-fence, 10 gen-acquire-fence, 11 drain,
		// 12 enqueue-wait, 13 gate-wait. start_ns is on the DiagNowNs
		// clock; the blocks line prints it relative to the diag epoch
		// (first 3k activity) at millisecond precision, so the
		// fractional part and the spacing between events are readable
		// even though the epoch is not the log's own zero.
		struct DiagBlock
		{
			u64 start_ns = 0;
			u32 dur_us = 0;
			u8 kind = 0;
		};
		constexpr size_t DIAG_BLOCKS_KEPT = 24;
		std::mutex s_diag_blocks_mutex;
		std::array<DiagBlock, DIAG_BLOCKS_KEPT> s_diag_blocks{};
		size_t s_diag_blocks_kept = 0;
		u32 s_diag_blocks_total = 0;
		std::atomic<u64> s_diag_epoch_ns{0};

		u64 DiagNowNs()
		{
			return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch())
				.count());
		}

		void DiagUpdateMax(std::atomic<u64>& slot, u64 value)
		{
			if (!DiagnosticsEnabled())
				return;
			u64 prev = slot.load(std::memory_order_relaxed);
			while (prev < value && !slot.compare_exchange_weak(prev, value, std::memory_order_relaxed))
			{
			}
		}

		void DiagUpdateMin(std::atomic<u64>& slot, u64 value)
		{
			if (!DiagnosticsEnabled())
				return;
			u64 prev = slot.load(std::memory_order_relaxed);
			while ((prev == 0 || prev > value) &&
				!slot.compare_exchange_weak(prev, value, std::memory_order_relaxed))
			{
			}
		}

		// Step 3k: the diag epoch — the first 3k note of the session.
		// Block start times are printed relative to it; what matters is
		// the fractional part (1 s grid alignment) and the spacing
		// between events, both epoch-independent.
		u64 DiagEpochNs(u64 now_ns)
		{
			u64 epoch = s_diag_epoch_ns.load(std::memory_order_relaxed);
			if (epoch == 0)
			{
				u64 expected = 0;
				if (s_diag_epoch_ns.compare_exchange_strong(expected, now_ns, std::memory_order_relaxed))
					epoch = now_ns;
				else
					epoch = expected;
			}
			return epoch;
		}

		// Step 3k: keep one >50 ms event for the blocks line. Called
		// from the GS thread, the worker and the presenter, so the list
		// is mutex'd; the events are rare by construction. end_ns is
		// when the wait finished, so the start is end minus duration.
		void DiagNoteBlockEvent(u8 kind, u64 dur_ns, u64 end_ns)
		{
			if (dur_ns <= 50ull * 1000 * 1000)
				return;
			DiagEpochNs(end_ns);
			std::lock_guard lock(s_diag_blocks_mutex);
			s_diag_blocks_total++;
			if (s_diag_blocks_kept < DIAG_BLOCKS_KEPT)
			{
				DiagBlock& b = s_diag_blocks[s_diag_blocks_kept++];
				b.start_ns = end_ns > dur_ns ? end_ns - dur_ns : 0;
				b.dur_us = static_cast<u32>(std::min<u64>(dur_ns / 1000, 0xffffffffull));
				b.kind = kind;
			}
		}

		const char* DiagBlockKindName(u8 kind)
		{
			switch (kind)
			{
				case 0: return "gscall";
				case 1: return "gslock";
				case 2: return "wcall";
				case 3: return "wlock";
				case 4: return "present";
				case 5: return "gsacq";
				case 6: return "genacq";
				case 7: return "gsfence";
				case 8: return "gsspin";
				case 9: return "slotfence";
				case 10: return "genacqfence";
				case 11: return "drain";
				case 12: return "enqwait";
				case 13: return "gatewait";
				default: return "?";
			}
		}

		/// Step 3i: fold one pacer decision into the window counters above.
		/// Runs on the GS thread at post time, immediately after the
		/// WantedGenerations call it describes, so the record is always the
		/// one that produced the `wanted` the job is about to carry.
		void NotePacerDiag(const Vulkan::FrameGenPacerDiag& d)
		{
			if (!DiagnosticsEnabled())
				return;
			s_diag_pacer_calls++;
			s_diag_pacer_want[std::min<size_t>(d.generations, 3)]++;
			switch (d.zero)
			{
				case Vulkan::FrameGenPacerZero::Ceiling: s_diag_pacer_z_ceiling++; break;
				case Vulkan::FrameGenPacerZero::First: s_diag_pacer_z_first++; break;
				case Vulkan::FrameGenPacerZero::NonPositive: s_diag_pacer_z_nonpos++; break;
				case Vulkan::FrameGenPacerZero::Slow: s_diag_pacer_z_slow++; break;
				case Vulkan::FrameGenPacerZero::Burst: s_diag_pacer_z_burst++; break;
				case Vulkan::FrameGenPacerZero::Stabilizing: s_diag_pacer_z_stab++; break;
				case Vulkan::FrameGenPacerZero::Unavailable: s_diag_pacer_z_unavail++; break;
				case Vulkan::FrameGenPacerZero::FixedZero: s_diag_pacer_z_fixed++; break;
				case Vulkan::FrameGenPacerZero::TargetBudget:
				case Vulkan::FrameGenPacerZero::TargetCredit: s_diag_pacer_z_target++; break;
				case Vulkan::FrameGenPacerZero::None: break;
			}
			if (d.early_exit)
				s_diag_pacer_z_eexit++;
			if (d.has_interval)
			{
				if (s_diag_pacer_raw_n == 0 || d.interval_ms < s_diag_pacer_raw_min_ms)
					s_diag_pacer_raw_min_ms = d.interval_ms;
				if (s_diag_pacer_raw_n == 0 || d.interval_ms > s_diag_pacer_raw_max_ms)
					s_diag_pacer_raw_max_ms = d.interval_ms;
				s_diag_pacer_raw_sum_ms += static_cast<double>(d.interval_ms);
				if (s_diag_pacer_raw_n == 0 || d.smoothed_ms < s_diag_pacer_sm_min_ms)
					s_diag_pacer_sm_min_ms = d.smoothed_ms;
				if (s_diag_pacer_raw_n == 0 || d.smoothed_ms > s_diag_pacer_sm_max_ms)
					s_diag_pacer_sm_max_ms = d.smoothed_ms;
				s_diag_pacer_sm_sum_ms += static_cast<double>(d.smoothed_ms);
				s_diag_pacer_raw_n++;
			}
			s_diag_pacer_target = d.target_rate;
			s_diag_pacer_ceiling = static_cast<u32>(d.ceiling);
			s_diag_pacer_limit = static_cast<u32>(d.limit);
		}

		/// Book frames as they reach the presentation engine and republish the rate once a
		/// second. Called on the declined paths too, with nothing generated: a real frame still
		/// went out, and a counter that stops updating whenever generation is skipped would sit
		/// on its last value through an entire pause menu.
		void NoteFramesDisplayed(u32 real, u32 generated)
		{
			s_fps_real += real;
			s_fps_generated += generated;

			const u64 now = Common::Timer::GetCurrentValue();
			if (s_fps_window_start == 0)
			{
				s_fps_window_start = now;
				return;
			}
			const double secs = Common::Timer::ConvertValueToSeconds(now - s_fps_window_start);
			if (secs < 1.0)
				return;

			s_display_fps.store(static_cast<float>((s_fps_real + s_fps_generated) / secs), std::memory_order_relaxed);
			const float gpu_ms = s_gpu_samples ? static_cast<float>(s_gpu_ns_sum / s_gpu_samples / 1e6) : 0.0f;
			s_gpu_ms.store(gpu_ms, std::memory_order_relaxed);
			s_gpu_ns_sum = 0.0;
			s_gpu_samples = 0;
			// In the log every ten seconds, so a session can be measured without the overlay.
			// The 10 s window runs on wall time, not GPU samples: a
			// window where generation never ran (acquire failing
			// throughout) is exactly the one the anomaly line and the
			// counter reset must not skip.
			if (++s_gpu_log_windows >= 10)
			{
				s_gpu_log_windows = 0;
				// N-layer slice 4: the detailed lines below are dev-log
				// only (Verbose Logging); in normal play this window is
				// silent unless something actually went wrong in it —
				// a >50 ms submit block (the drawable-starvation
				// signature steps 3k-3u hunted), a presenter drain that
				// hit its bound, or a failed generated-frame acquire.
				// Peek before the dev lines exchange the counters away.
				{
					const u32 big = s_diag_gs_call_big.load(std::memory_order_relaxed) +
						s_diag_w_call_big.load(std::memory_order_relaxed);
					const u32 tmo = s_diag_pdrain_tmo.load(std::memory_order_relaxed);
					if (big > 0 || tmo > 0 || s_diag_acquire_fail > 0)
					{
						Console.Warning("LSFG: anomaly in the last 10 s: big submit blocks=%u, "
										"presenter drain timeouts=%u, generated-frame acquire "
										"failures=%u (last result %d). Enable Verbose Logging for "
										"the detailed LSFG diagnostics.",
							big, tmo, s_diag_acquire_fail, s_diag_last_acquire);
					}
				}
				// The swap chain's acquire statistics exist only for the
				// dev line below; keep their per-acquire timestamps off
				// in normal play, and follow a mid-session Verbose
				// Logging toggle within one window.
				VKSwapChain::SetPresentStatsEnabled(DiagnosticsEnabled());
				DevCon.WriteLn("LSFG GPU: %.2f ms per frame (%ux%u %s%s).", gpu_ms, s_last_run_extent.width,
					s_last_run_extent.height, s_last_run_game ? "game image" : "screen",
					s_fp16_active.load(std::memory_order_relaxed) ? ", fp16" : "");
				DevCon.WriteLn("LSFG diag: frames=%u nocontent=%u other=%u pacer0=%u noavail=%u acqfail=%u "
								"(last=%d) presented=%u. pacer: calls=%u w0=%u w1=%u w2=%u w3=%u zceil=%u zfirst=%u "
								"znonpos=%u zslow=%u zburst=%u zstab=%u zeexit=%u zunav=%u zfix=%u ztgt=%u raw=%.1f/%.1f/%.1f "
								"sm=%.1f/%.1f/%.1f tgt=%.0f ceil=%u lim=%u.",
					s_diag_frames, s_diag_no_content, s_diag_other, s_diag_pacer_zero, s_diag_no_available,
					s_diag_acquire_fail, s_diag_last_acquire, s_diag_presented,
					s_diag_pacer_calls, s_diag_pacer_want[0], s_diag_pacer_want[1], s_diag_pacer_want[2],
					s_diag_pacer_want[3], s_diag_pacer_z_ceiling, s_diag_pacer_z_first, s_diag_pacer_z_nonpos,
					s_diag_pacer_z_slow, s_diag_pacer_z_burst, s_diag_pacer_z_stab, s_diag_pacer_z_eexit, s_diag_pacer_z_unavail,
					s_diag_pacer_z_fixed, s_diag_pacer_z_target,
					static_cast<double>(s_diag_pacer_raw_min_ms),
					s_diag_pacer_raw_n ? s_diag_pacer_raw_sum_ms / static_cast<double>(s_diag_pacer_raw_n) : 0.0,
					static_cast<double>(s_diag_pacer_raw_max_ms),
					static_cast<double>(s_diag_pacer_sm_min_ms),
					s_diag_pacer_raw_n ? s_diag_pacer_sm_sum_ms / static_cast<double>(s_diag_pacer_raw_n) : 0.0,
					static_cast<double>(s_diag_pacer_sm_max_ms),
					static_cast<double>(s_diag_pacer_target), s_diag_pacer_ceiling, s_diag_pacer_limit);
				// N-layer slice 2 measurement: which
				// multiplier ran, how many generated chains were adopted,
				// and how many generated presents each layer carried in
				// this window. Split x4 at production 60 reads
				// multiplier=4 adopted=3 gen_presented=600/600/600.
				DevCon.WriteLn("[LSFG nlayer] multiplier=%u adopted=%zu gen_presented=%u/%u/%u.",
					s_multiplier, s_gen_swap_chain_count, s_diag_gen_presented[0], s_diag_gen_presented[1],
					s_diag_gen_presented[2]);
				DevCon.WriteLn("LSFG waits: slot=%llums genloop=%llums enq=%llums pres=%llums.",
					static_cast<unsigned long long>(s_diag_slotwait_ns / 1000000),
					static_cast<unsigned long long>(s_diag_genloop_ns / 1000000),
					static_cast<unsigned long long>(s_diag_enqwait_ns.exchange(0, std::memory_order_relaxed) / 1000000),
					static_cast<unsigned long long>(s_diag_pres_ns.exchange(0, std::memory_order_relaxed) / 1000000));
				const VKSwapChain::PresentStats ps = VKSwapChain::GetPresentStats();
				const u64 acq_n = ps.acquire_count - s_prev_acq_count;
				const double acq_ms = ps.acquire_total_ms - s_prev_acq_total_ms;
				DevCon.WriteLn("LSFG acquire: avg=%.2fms n=%llu total=%llums.",
					acq_n ? acq_ms / static_cast<double>(acq_n) : 0.0,
					static_cast<unsigned long long>(acq_n),
					static_cast<unsigned long long>(acq_ms));
				s_prev_acq_count = ps.acquire_count;
				s_prev_acq_total_ms = ps.acquire_total_ms;
				DevCon.WriteLn("LSFG caller: submit=%llums pwg=%llums acq=%llums fence=%llums.",
					static_cast<unsigned long long>(s_diag_submit_ns.exchange(0, std::memory_order_relaxed) / 1000000),
					static_cast<unsigned long long>(s_diag_pwg_ns.exchange(0, std::memory_order_relaxed) / 1000000),
					static_cast<unsigned long long>(s_diag_cacq_ns.exchange(0, std::memory_order_relaxed) / 1000000),
					static_cast<unsigned long long>(s_diag_fence_ns.exchange(0, std::memory_order_relaxed) / 1000000));
				// Step 3e: where the rest of the frame cycle lives. presmax is
				// the longest single present on the presenter thread; jobavg /
				// jobmax are a posted job's post-to-completion latency over
				// jobn jobs; gacq is the job's own acquire stall (split out of
				// genloop); begin / ufg / bacq are DoBeginPresent's total, its
				// UpdateFrameGeneration call and its acquire sequence; rec is
				// the composition recording interval; submitfn is the whole
				// SubmitCommandBuffer call (submit above is only the
				// vkQueueSubmit inside it). Totals are per window, like the
				// caller line; the maxes and the average are per call.
				DevCon.WriteLn("LSFG path: presmax=%.2fms jobavg=%.2fms jobmax=%.2fms jobn=%u "
								"gacq=%llums gacqmax=%.2fms begin=%llums ufg=%llums bacq=%llums rec=%llums submitfn=%llums.",
					static_cast<double>(s_diag_pres_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
					s_diag_job_count ? static_cast<double>(s_diag_job_ns) / static_cast<double>(s_diag_job_count) / 1e6 : 0.0,
					static_cast<double>(s_diag_job_max_ns) / 1e6, s_diag_job_count,
					static_cast<unsigned long long>(s_diag_gacq_ns / 1000000),
					static_cast<double>(s_diag_gacq_max_ns) / 1e6,
					static_cast<unsigned long long>(s_diag_begin_ns.exchange(0, std::memory_order_relaxed) / 1000000),
					static_cast<unsigned long long>(s_diag_ufg_ns.exchange(0, std::memory_order_relaxed) / 1000000),
					static_cast<unsigned long long>(s_diag_bacq_ns.exchange(0, std::memory_order_relaxed) / 1000000),
					static_cast<unsigned long long>(s_diag_rec_ns.exchange(0, std::memory_order_relaxed) / 1000000),
					static_cast<unsigned long long>(s_diag_submitfn_ns.exchange(0, std::memory_order_relaxed) / 1000000));
				// Step 3k: the block hunt. gssub / wsub split each
				// thread's submit into mutex wait (lock) and the
				// vkQueueSubmit call itself, as total/max over n calls
				// with big = calls over 50 ms; recmax / submitfnmax bound
				// the recording interval and the whole present submit;
				// presn / presint are the presenter's issued count and
				// present-start interval distribution; gsacq / bacqmax
				// bound the GS thread's acquires. The blocks line then
				// lists every >50 ms event by start time (seconds from
				// the diag epoch, millisecond precision) and duration,
				// in start order. Step 3l appended the gate fields (the
				// pre-submit job wait), step 3m the pdrain fields (the
				// presenter-queue drain after it, with tmo counting
				// drains that hit their 100 ms bound; step 3u added r1,
				// gate passes under its relaxed predicate — reverted
				// after Build #58, so r1 must stay 0). Step 3n removed
				// the gate fields with the job wait and crashed on
				// device; step 3o restored both, and appends the cycle
				// line below decomposing the remaining frame period.
				{
					const u32 pres_int_n = s_diag_pres_int_n.exchange(0, std::memory_order_relaxed);
					const u32 gs_acq_n = s_diag_gs_acq_n.exchange(0, std::memory_order_relaxed);
					const u64 gs_acq_ns = s_diag_gs_acq_ns.exchange(0, std::memory_order_relaxed);
					DevCon.WriteLn("LSFG blockdiag: gssub n=%u lock=%llu/%.1fms call=%llu/%.1fms big=%u "
									"wsub n=%u lock=%llu/%.1fms call=%llu/%.1fms big=%u recmax=%.1fms submitfnmax=%.1fms "
									"presn=%u presint=%.2f/%.2f/%.2fms gsacq n=%u avg=%.2fms max=%.1fms bacqmax=%.1fms "
								"gate n=%u tot=%llums max=%.1fms pdrain n=%u tot=%llums max=%.1fms tmo=%u r1=%u "
								"pace n=%u tot=%llums max=%.1fms.",
						s_diag_gs_submit_n.exchange(0, std::memory_order_relaxed),
						static_cast<unsigned long long>(s_diag_gs_lock_ns.exchange(0, std::memory_order_relaxed) / 1000000),
						static_cast<double>(s_diag_gs_lock_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
						static_cast<unsigned long long>(s_diag_gs_call_ns.exchange(0, std::memory_order_relaxed) / 1000000),
						static_cast<double>(s_diag_gs_call_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
						s_diag_gs_call_big.exchange(0, std::memory_order_relaxed),
						s_diag_w_submit_n.exchange(0, std::memory_order_relaxed),
						static_cast<unsigned long long>(s_diag_w_lock_ns.exchange(0, std::memory_order_relaxed) / 1000000),
						static_cast<double>(s_diag_w_lock_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
						static_cast<unsigned long long>(s_diag_w_call_ns.exchange(0, std::memory_order_relaxed) / 1000000),
						static_cast<double>(s_diag_w_call_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
						s_diag_w_call_big.exchange(0, std::memory_order_relaxed),
						static_cast<double>(s_diag_rec_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
						static_cast<double>(s_diag_submitfn_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
						s_diag_pres_n.exchange(0, std::memory_order_relaxed),
						static_cast<double>(s_diag_pres_int_min_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
						pres_int_n ? static_cast<double>(s_diag_pres_int_ns.exchange(0, std::memory_order_relaxed)) /
										 static_cast<double>(pres_int_n) / 1e6
								   : 0.0,
						static_cast<double>(s_diag_pres_int_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
						gs_acq_n,
						gs_acq_n ? static_cast<double>(gs_acq_ns) / static_cast<double>(gs_acq_n) / 1e6 : 0.0,
						static_cast<double>(s_diag_gs_acq_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
						static_cast<double>(s_diag_bacq_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
						s_diag_gate_n.exchange(0, std::memory_order_relaxed),
						static_cast<unsigned long long>(s_diag_gate_ns.exchange(0, std::memory_order_relaxed) / 1000000),
						static_cast<double>(s_diag_gate_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
						s_diag_pdrain_n.exchange(0, std::memory_order_relaxed),
						static_cast<unsigned long long>(s_diag_pdrain_ns.exchange(0, std::memory_order_relaxed) / 1000000),
						static_cast<double>(s_diag_pdrain_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
						s_diag_pdrain_tmo.exchange(0, std::memory_order_relaxed),
						s_diag_pdrain_r1_n.exchange(0, std::memory_order_relaxed),
						s_diag_pace_n.exchange(0, std::memory_order_relaxed),
						static_cast<unsigned long long>(s_diag_pace_ns.exchange(0, std::memory_order_relaxed) / 1000000),
						static_cast<double>(s_diag_pace_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6);
					std::array<DiagBlock, DIAG_BLOCKS_KEPT> blocks{};
					size_t kept = 0;
					u32 total = 0;
					{
						std::lock_guard lock(s_diag_blocks_mutex);
						blocks = s_diag_blocks;
						kept = s_diag_blocks_kept;
						total = s_diag_blocks_total;
						s_diag_blocks_kept = 0;
						s_diag_blocks_total = 0;
					}
					std::sort(blocks.begin(), blocks.begin() + static_cast<std::ptrdiff_t>(kept),
						[](const DiagBlock& a, const DiagBlock& b) { return a.start_ns < b.start_ns; });
					const u64 epoch = DiagEpochNs(DiagNowNs());
					std::string line = fmt::format("LSFG blocks: n={} shown={}", total, kept);
					for (size_t i = 0; i < kept; i++)
					{
						line += fmt::format(" {}@{:.3f}+{:.1f}ms", DiagBlockKindName(blocks[i].kind),
							blocks[i].start_ns > epoch
								? static_cast<double>(blocks[i].start_ns - epoch) / 1e9
								: 0.0,
							static_cast<double>(blocks[i].dur_us) / 1000.0);
					}
					line += ".";
					DevCon.WriteLn("%s", line.c_str());
				}
				// Step 3o: the frame period decomposed (see the counter
				// block for what each segment is). Averages are per
				// counted call; the job segments are window totals in
				// ms, to be read against jobn and jobavg on the path
				// line and slot/genloop on the waits line.
				{
					const u32 runway_n = s_diag_cyc_runway_n.exchange(0, std::memory_order_relaxed);
					const u32 imghold_n = s_diag_cyc_imghold_n.exchange(0, std::memory_order_relaxed);
					const u32 fence_n = s_diag_cyc_fence_n.exchange(0, std::memory_order_relaxed);
					const u32 fage_n = s_diag_cyc_fage_n.exchange(0, std::memory_order_relaxed);
					DevCon.WriteLn("LSFG cycle: cb1=%u cb2=%u spinsig=%u def=%u runway avg=%.2fms max=%.1fms n=%u "
									"imghold avg=%.2fms max=%.1fms n=%u fence avg=%.2fms max=%.1fms n=%u "
									"fage avg=%.2fms max=%.1fms n=%u pickup avg=%.2fms max=%.1fms "
									"jproc=%llums genfence=%llums/%.1fms jend=%llums jenq=%llums.",
						s_diag_cyc_cb1_n.exchange(0, std::memory_order_relaxed),
						s_diag_cyc_cb2_n.exchange(0, std::memory_order_relaxed),
						s_diag_cyc_spinsig_n.exchange(0, std::memory_order_relaxed),
						s_diag_cyc_deferred_n.exchange(0, std::memory_order_relaxed),
						runway_n ? static_cast<double>(s_diag_cyc_runway_ns.exchange(0, std::memory_order_relaxed)) /
									   static_cast<double>(runway_n) / 1e6
								 : 0.0,
						static_cast<double>(s_diag_cyc_runway_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
						runway_n,
						imghold_n ? static_cast<double>(s_diag_cyc_imghold_ns.exchange(0, std::memory_order_relaxed)) /
										static_cast<double>(imghold_n) / 1e6
								  : 0.0,
						static_cast<double>(s_diag_cyc_imghold_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
						imghold_n,
						fence_n ? static_cast<double>(s_diag_cyc_fence_ns.exchange(0, std::memory_order_relaxed)) /
									  static_cast<double>(fence_n) / 1e6
								: 0.0,
						static_cast<double>(s_diag_cyc_fence_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
						fence_n,
						fage_n ? static_cast<double>(s_diag_cyc_fage_ns.exchange(0, std::memory_order_relaxed)) /
									 static_cast<double>(fage_n) / 1e6
							   : 0.0,
						static_cast<double>(s_diag_cyc_fage_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
						fage_n,
						s_diag_job_count ? static_cast<double>(s_diag_cyc_pickup_ns) /
											   static_cast<double>(s_diag_job_count) / 1e6
										 : 0.0,
						static_cast<double>(s_diag_cyc_pickup_max_ns) / 1e6,
						static_cast<unsigned long long>(s_diag_cyc_jproc_ns / 1000000),
						static_cast<unsigned long long>(s_diag_cyc_genfence_ns / 1000000),
						static_cast<double>(s_diag_cyc_genfence_max_ns) / 1e6,
						static_cast<unsigned long long>(s_diag_cyc_jend_ns / 1000000),
						static_cast<unsigned long long>(s_diag_cyc_jenq_ns / 1000000));
				}
				s_diag_frames = s_diag_no_content = s_diag_other = s_diag_pacer_zero = 0;
				s_diag_no_available = s_diag_acquire_fail = s_diag_presented = 0;
				s_diag_gen_presented = {};
				s_diag_slotwait_ns = s_diag_genloop_ns = 0;
				s_diag_job_ns = s_diag_job_max_ns = s_diag_gacq_ns = s_diag_gacq_max_ns = 0;
				s_diag_job_count = 0;
				s_diag_cyc_pickup_ns = s_diag_cyc_pickup_max_ns = 0;
				s_diag_cyc_jproc_ns = s_diag_cyc_genfence_ns = s_diag_cyc_genfence_max_ns = 0;
				s_diag_cyc_jend_ns = s_diag_cyc_jenq_ns = 0;
				s_diag_pacer_calls = 0;
				s_diag_pacer_want[0] = s_diag_pacer_want[1] = s_diag_pacer_want[2] = s_diag_pacer_want[3] = 0;
				s_diag_pacer_z_ceiling = s_diag_pacer_z_first = s_diag_pacer_z_nonpos = 0;
				s_diag_pacer_z_slow = s_diag_pacer_z_burst = s_diag_pacer_z_stab = 0;
				s_diag_pacer_z_eexit = 0;
				s_diag_pacer_z_unavail = s_diag_pacer_z_fixed = s_diag_pacer_z_target = 0;
				s_diag_pacer_raw_n = 0;
				s_diag_pacer_raw_sum_ms = s_diag_pacer_sm_sum_ms = 0.0;
				s_diag_pacer_raw_min_ms = s_diag_pacer_raw_max_ms = 0.0f;
				s_diag_pacer_sm_min_ms = s_diag_pacer_sm_max_ms = 0.0f;
				s_diag_pacer_target = 0.0f;
				s_diag_pacer_ceiling = s_diag_pacer_limit = 0;
			}
			s_fps_window_start = now;
			s_fps_real = 0;
			s_fps_generated = 0;
		}

		/// A plain layout transition on a whole colour image.
		///
		/// The ported passes handle their own barriers, but they speak Eden's convention where a
		/// presentable image lives in GENERAL. PCSX2's swap chain images are in PRESENT_SRC_KHR
		/// when we get them and must be back in it to be presented, so these bracket the calls.
		void TransitionImage(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
			VkAccessFlags src_access, VkAccessFlags dst_access)
		{
			VkImageMemoryBarrier barrier = {};
			barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			barrier.srcAccessMask = src_access;
			barrier.dstAccessMask = dst_access;
			barrier.oldLayout = from;
			barrier.newLayout = to;
			barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.image = image;
			barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
				0, 0, nullptr, 0, nullptr, 1, &barrier);
		}

		/// Room for this frame's overlay in one of a slot's buffers, grown in steps so a busier
		/// overlay doesn't allocate every frame. Only called once the slot's fence has signalled, so
		/// a buffer it replaces is no longer read.
		bool ReserveOverlayBuffer(Vulkan::vk::Buffer& buffer, VkDeviceSize& capacity, VkDeviceSize needed,
			VkBufferUsageFlags usage)
		{
			if (buffer && capacity >= needed)
				return true;
			VkDeviceSize size = 64 * 1024;
			while (size < needed)
				size *= 2;
			VkBufferCreateInfo ci = {};
			ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
			ci.size = size;
			ci.usage = usage;
			ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
			buffer = s_allocator->CreateBuffer(ci, Vulkan::MemoryUsage::Upload);
			capacity = (buffer && buffer.Mapped().data()) ? size : 0;
			return capacity != 0;
		}

		/// Prepares this frame's ImGui overlay to be drawn on each generated frame, since the game image
		/// they are made from has none. The draw data stays valid until the next ImGuiManager::NewFrame,
		/// which comes after this present, but it is copied into the slot's own buffers because the GS
		/// reclaims its stream buffers when ITS frame is done, which can be before this slot is.
		/// False when there is something to draw and it can't be; frame generation then works on the
		/// finished screen, where the GS drew the overlay itself.
		bool PrepareOverlay(FrameSlot& slot)
		{
			slot.overlay_draws.clear();
			if (!ImGui::GetCurrentContext())
				return true;
			const ImDrawData* const data = ImGui::GetDrawData();
			if (!data || !data->Valid || data->CmdLists.Size == 0 || data->TotalIdxCount <= 0)
				return true;
			if (s_overlay_pass == VK_NULL_HANDLE)
				return false;

			static_assert(sizeof(ImDrawIdx) == sizeof(u16));
			if (!ReserveOverlayBuffer(slot.overlay_vertices, slot.overlay_vertex_bytes,
					sizeof(ImDrawVert) * static_cast<VkDeviceSize>(data->TotalVtxCount), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) ||
				!ReserveOverlayBuffer(slot.overlay_indices, slot.overlay_index_bytes,
					sizeof(ImDrawIdx) * static_cast<VkDeviceSize>(data->TotalIdxCount), VK_BUFFER_USAGE_INDEX_BUFFER_BIT))
			{
				return false;
			}

			GSDeviceVK* const dev = GSDeviceVK::GetInstance();
			const bool push = dev->UsesPushDescriptors();
			if (!push)
				vkResetDescriptorPool(s_vk_device, slot.overlay_pool, 0);

			u8* const vertices = slot.overlay_vertices.Mapped().data();
			u8* const indices = slot.overlay_indices.Mapped().data();
			u32 vertex_base = 0;
			u32 index_base = 0;
			// Like RenderImGui, a draw without a texture keeps the one before it.
			VkImageView view = VK_NULL_HANDLE;
			VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
			VkDescriptorSet set = VK_NULL_HANDLE;
			for (int n = 0; n < data->CmdLists.Size; n++)
			{
				const ImDrawList* const list = data->CmdLists[n];
				std::memcpy(vertices + vertex_base * sizeof(ImDrawVert), list->VtxBuffer.Data,
					sizeof(ImDrawVert) * static_cast<size_t>(list->VtxBuffer.Size));
				std::memcpy(indices + index_base * sizeof(ImDrawIdx), list->IdxBuffer.Data,
					sizeof(ImDrawIdx) * static_cast<size_t>(list->IdxBuffer.Size));

				for (int cmd_i = 0; cmd_i < list->CmdBuffer.Size; cmd_i++)
				{
					const ImDrawCmd* const pcmd = &list->CmdBuffer[cmd_i];
					if (pcmd->UserCallback)
						continue;

					const GSVector4 clip = GSVector4::load<false>(&pcmd->ClipRect);
					if ((clip.zwzw() <= clip.xyxy()).mask() != 0)
						continue;

					if (const GSTextureVK* const tex = reinterpret_cast<const GSTextureVK*>(pcmd->GetTexID()))
					{
						if (tex->GetView() != view)
						{
							view = tex->GetView();
							layout = tex->GetVkLayout();
							if (!push)
							{
								const VkDescriptorSetLayout ds_layout = dev->GetUtilityDescriptorSetLayout();
								const VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
									nullptr, slot.overlay_pool, 1, &ds_layout};
								if (vkAllocateDescriptorSets(s_vk_device, &ai, &set) != VK_SUCCESS)
								{
									slot.overlay_draws.clear();
									return false;
								}
								const VkDescriptorImageInfo info = {dev->GetLinearSampler(), view, layout};
								const VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0,
									1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &info, nullptr, nullptr};
								vkUpdateDescriptorSets(s_vk_device, 1, &write, 0, nullptr);
							}
						}
					}
					if (view == VK_NULL_HANDLE)
						continue;

					const GSVector4i scissor = GSVector4i(clip).max_i32(GSVector4i::zero());
					OverlayDraw& draw = slot.overlay_draws.emplace_back();
					draw.scissor = {{scissor.left, scissor.top},
						{static_cast<u32>(scissor.width()), static_cast<u32>(scissor.height())}};
					draw.view = view;
					draw.layout = layout;
					draw.set = set;
					draw.index_count = pcmd->ElemCount;
					draw.first_index = index_base + pcmd->IdxOffset;
					draw.vertex_offset = static_cast<s32>(vertex_base + pcmd->VtxOffset);
				}

				vertex_base += static_cast<u32>(list->VtxBuffer.Size);
				index_base += static_cast<u32>(list->IdxBuffer.Size);
			}
			slot.overlay_vertices.Flush();
			slot.overlay_indices.Flush();
			return true;
		}

		/// Draws the prepared overlay into `framebuffer`'s swap chain image, which must be in
		/// COLOR_ATTACHMENT_OPTIMAL and is left there. Uses the state RenderImGui draws in: a
		/// full-screen viewport, a scissor per draw, the linear sampler.
		void DrawOverlay(VkCommandBuffer cmd, VkFramebuffer framebuffer, const FrameSlot& slot)
		{
			GSDeviceVK* const dev = GSDeviceVK::GetInstance();
			const VkRenderPassBeginInfo rp = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, s_overlay_pass,
				framebuffer, {{0, 0}, s_extent}, 0, nullptr};
			vkCmdBeginRenderPass(cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);

			const VkViewport viewport = {0.0f, 0.0f, static_cast<float>(s_extent.width),
				static_cast<float>(s_extent.height), 0.0f, 1.0f};
			vkCmdSetViewport(cmd, 0, 1, &viewport);
			// Dynamic in the ImGui pipeline, so they have to be set, though its blend never reads them.
			const float blend_constants[4] = {};
			vkCmdSetBlendConstants(cmd, blend_constants);
			vkCmdSetLineWidth(cmd, 1.0f);

			const VkPipelineLayout layout = dev->GetUtilityPipelineLayout();
			vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dev->GetImGuiPipeline());
			const float uniforms[4] = {2.0f / static_cast<float>(s_extent.width),
				2.0f / static_cast<float>(s_extent.height), -1.0f, -1.0f};
			vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
				sizeof(uniforms), uniforms);
			const VkBuffer vertex_buffer = *slot.overlay_vertices;
			const VkDeviceSize vertex_offset = 0;
			vkCmdBindVertexBuffers(cmd, 0, 1, &vertex_buffer, &vertex_offset);
			vkCmdBindIndexBuffer(cmd, *slot.overlay_indices, 0, VK_INDEX_TYPE_UINT16);

			const bool push = dev->UsesPushDescriptors();
			VkImageView bound = VK_NULL_HANDLE;
			for (const OverlayDraw& draw : slot.overlay_draws)
			{
				vkCmdSetScissor(cmd, 0, 1, &draw.scissor);
				if (draw.view != bound)
				{
					if (push)
					{
						const VkDescriptorImageInfo info = {dev->GetLinearSampler(), draw.view, draw.layout};
						const VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE,
							0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &info, nullptr, nullptr};
						vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &write);
					}
					else
					{
						vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &draw.set, 0, nullptr);
					}
					bound = draw.view;
				}
				vkCmdDrawIndexed(cmd, draw.index_count, 1, draw.first_index, draw.vertex_offset, 0);
			}

			vkCmdEndRenderPass(cmd);
		}

		void DestroyResources()
		{
			if (s_vk_device == VK_NULL_HANDLE)
				return;

			for (GenImage& g : s_gen_images)
			{
				if (g.view != VK_NULL_HANDLE)
					vkDestroyImageView(s_vk_device, g.view, nullptr);
				g.image = Vulkan::vk::Image(); // releases the VMA allocation
			}
			s_gen_images.clear();
			s_capture.image = Vulkan::vk::Image();
			s_capture_extent = {};
			s_captured = false;

			for (FrameSlot& slot : s_slots)
			{
				if (slot.overlay_pool != VK_NULL_HANDLE)
					vkDestroyDescriptorPool(s_vk_device, slot.overlay_pool, nullptr);
				for (VkFence f : slot.acquire_fences)
				{
					if (f != VK_NULL_HANDLE)
						vkDestroyFence(s_vk_device, f, nullptr);
				}
				for (VkSemaphore sem : slot.done_sems)
				{
					if (sem != VK_NULL_HANDLE)
						vkDestroySemaphore(s_vk_device, sem, nullptr);
				}
				if (slot.fence != VK_NULL_HANDLE)
					vkDestroyFence(s_vk_device, slot.fence, nullptr);
			}
			s_slots.clear();
			s_overlay_pass = VK_NULL_HANDLE;

			if (s_query_pool != VK_NULL_HANDLE)
			{
				vkDestroyQueryPool(s_vk_device, s_query_pool, nullptr);
				s_query_pool = VK_NULL_HANDLE;
			}
			s_gpu_ns_sum = 0.0;
			s_gpu_samples = 0;
			s_gpu_ms.store(0.0f, std::memory_order_relaxed);

			if (s_cmd_pool != VK_NULL_HANDLE)
			{
				// Frees every command buffer allocated from it.
				vkDestroyCommandPool(s_vk_device, s_cmd_pool, nullptr);
				s_cmd_pool = VK_NULL_HANDLE;
			}
		}

		bool CreateResources(GSDeviceVK* dev, VKSwapChain* swap_chain)
		{
			const VkCommandPoolCreateInfo pool_ci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
				VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, dev->GetGraphicsQueueFamilyIndex()};
			if (vkCreateCommandPool(s_vk_device, &pool_ci, nullptr, &s_cmd_pool) != VK_SUCCESS)
				return false;

			// One slot per swap chain image: that is the depth at which the presentation engine
			// can already be holding work, so it is the depth at which reuse becomes safe.
			const u32 count = swap_chain->GetImageCount();
			s_slots.resize(count);

			VkSemaphoreCreateInfo sem_ci = {};
			sem_ci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
			VkFenceCreateInfo fence_ci = {};
			fence_ci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
			for (FrameSlot& slot : s_slots)
			{
				const VkCommandBufferAllocateInfo cmd_ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
					nullptr, s_cmd_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
				if (vkAllocateCommandBuffers(s_vk_device, &cmd_ai, &slot.cmd) != VK_SUCCESS)
					return false;
				// Created UNSIGNALLED, with `submitted` false — the first use must not wait on a
				// fence that has never been submitted, which would block forever.
				if (vkCreateFence(s_vk_device, &fence_ci, nullptr, &slot.fence) != VK_SUCCESS)
					return false;
				for (VkFence& f : slot.acquire_fences)
				{
					if (vkCreateFence(s_vk_device, &fence_ci, nullptr, &f) != VK_SUCCESS)
						return false;
				}
				for (VkSemaphore& sem : slot.done_sems)
				{
					if (vkCreateSemaphore(s_vk_device, &sem_ci, nullptr, &sem) != VK_SUCCESS)
						return false;
				}
			}

			// One generation image per slot, per interpolated frame. Per-SLOT is what makes reuse
			// safe: the fence ring already proves slot N's command buffer has finished before
			// slot N is touched again, and these are only ever referenced by that slot's buffer.
			const u32 per_frame = std::max<u32>(s_multiplier, 2u) - 1u;
			s_gen_images.resize(static_cast<size_t>(count) * per_frame);
			for (GenImage& g : s_gen_images)
			{
				VkImageCreateInfo ici = {};
				ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
				ici.imageType = VK_IMAGE_TYPE_2D;
				ici.format = s_format;
				ici.extent = {s_extent.width, s_extent.height, 1};
				ici.mipLevels = 1;
				ici.arrayLayers = 1;
				ici.samples = VK_SAMPLE_COUNT_1_BIT;
				ici.tiling = VK_IMAGE_TILING_OPTIMAL;
				// STORAGE to be dispatched into, TRANSFER_SRC to be copied out of. Ordinary
				// device-local images, which is the entire point — nothing here is a WSI image.
				ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
				ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
				ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

				g.image = s_allocator->CreateImage(ici);
				if (!g.image)
					return false;

				VkImageViewCreateInfo vci = {};
				vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
				vci.image = *g.image;
				vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
				vci.format = s_format;
				vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
				if (vkCreateImageView(s_vk_device, &vci, nullptr, &g.view) != VK_SUCCESS)
					return false;
			}

			// The game frame is copied into this (CaptureGameFrame). Not fatal: without it frame
			// generation works on the finished screen.
			{
				VkImageCreateInfo ici = {};
				ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
				ici.imageType = VK_IMAGE_TYPE_2D;
				ici.format = s_format;
				ici.extent = {s_extent.width, s_extent.height, 1};
				ici.mipLevels = 1;
				ici.arrayLayers = 1;
				ici.samples = VK_SAMPLE_COUNT_1_BIT;
				ici.tiling = VK_IMAGE_TILING_OPTIMAL;
				ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
				ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
				ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
				s_capture.image = s_allocator->CreateImage(ici);
				if (!s_capture.image)
					Console.Warning("LSFG: no image for the game frame; generating from the finished screen.");
			}

			// The overlay is drawn with the GS's ImGui pipeline in the GS's own pass for swap chain
			// images (the same key GSTextureVK::GetFramebuffer builds with). Not fatal either: without
			// it, generation works on the finished screen while the overlay is up.
			s_overlay_pass = dev->GetImGuiPipeline() != VK_NULL_HANDLE ?
								 dev->GetRenderPass(s_format, VK_FORMAT_UNDEFINED, VK_ATTACHMENT_LOAD_OP_LOAD,
									 VK_ATTACHMENT_STORE_OP_STORE) :
								 VK_NULL_HANDLE;
			if (s_overlay_pass != VK_NULL_HANDLE && !dev->UsesPushDescriptors())
			{
				const VkDescriptorPoolSize size = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kOverlaySets};
				const VkDescriptorPoolCreateInfo pool_ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0,
					kOverlaySets, 1, &size};
				for (FrameSlot& slot : s_slots)
				{
					if (vkCreateDescriptorPool(s_vk_device, &pool_ci, nullptr, &slot.overlay_pool) != VK_SUCCESS)
					{
						s_overlay_pass = VK_NULL_HANDLE;
						break;
					}
				}
			}
			if (s_overlay_pass == VK_NULL_HANDLE)
				Console.Warning("LSFG: can't draw the overlay on generated frames; the finished screen is used while it is up.");

			// Two timestamps per slot for frame generation's GPU time, if the graphics queue supports
			// them (the same test GSDeviceVK makes for its GPU timing). Without them the overlay
			// shows no time.
			const VkPhysicalDeviceLimits& limits = dev->GetDeviceProperties().limits;
			u32 family_count = 0;
			vkGetPhysicalDeviceQueueFamilyProperties(dev->GetPhysicalDevice(), &family_count, nullptr);
			std::vector<VkQueueFamilyProperties> families(family_count);
			vkGetPhysicalDeviceQueueFamilyProperties(dev->GetPhysicalDevice(), &family_count, families.data());
			const u32 family = dev->GetGraphicsQueueFamilyIndex();
			const u32 valid_bits = family < family_count ? families[family].timestampValidBits : 0;
			if (limits.timestampComputeAndGraphics && limits.timestampPeriod > 0.0f && valid_bits > 0)
			{
				const VkQueryPoolCreateInfo query_ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0,
					VK_QUERY_TYPE_TIMESTAMP, 2 * count, 0};
				if (vkCreateQueryPool(s_vk_device, &query_ci, nullptr, &s_query_pool) == VK_SUCCESS)
				{
					s_ns_per_tick = limits.timestampPeriod;
					s_tick_mask = valid_bits >= 64 ? ~0ull : ((1ull << valid_bits) - 1);
				}
			}

			return true;
		}
	} // namespace

	// Defined with the decoupled presenter further down; Shutdown stops it
	// before the frame-generation state is torn down.
	void StopPresenter();
	void StopStepWorker();
	void WaitForStepJobComplete();

	bool IsActive() { return s_active; }

	u32 GetMultiplier() { return s_active ? s_multiplier : 1u; }

	// Step 3z (two-layer display sync, slice c): tell the frontend
	// whether the generated-frame layer may alternate on screen, and
	// note generated present issue times for its display-link tick to
	// phase the hidden toggle against. Only Apple platforms have the
	// generated-frame view; elsewhere these compile away and generated
	// frames keep presenting through the main chain as before.
	void SetGenDisplayToggle(bool enabled, unsigned gen_layer_count = 1)
	{
#ifdef __APPLE__
		CocoaTools::SetGenLayerDisplayToggleEnabled(enabled, gen_layer_count);
#else
		(void)enabled;
		(void)gen_layer_count;
#endif
	}

	void NoteGenPresented(unsigned index = 0)
	{
#ifdef __APPLE__
		CocoaTools::NoteGenFramePresented(index);
#else
		(void)index;
#endif
	}

	void Shutdown()
	{
		// Step 3z: whatever happens below, the generated layer goes back
		// to hidden and stays there until a later Initialize adopts the
		// second chain again. First, so a re-initialisation (which calls
		// Shutdown) never leaves the toggle running against a chain that
		// is being torn down; the tick's staleness check would hide it
		// within a few refreshes anyway, this just makes it immediate.
		SetGenDisplayToggle(false);
		// The step worker (below) runs the generation body. Since step 3c a
		// job can still be outstanding when Shutdown runs — posting no
		// longer waits — so the drain inside StopStepWorker is load-bearing
		// now, not a formality: the worker finishes the posted job before it
		// honours the stop, and the join returns only after that. It cannot
		// deadlock: the job's waits are its slot fence, its bounded
		// acquires, and the presenter queue (the presenter is stopped only
		// after the worker, below), and its one lock — the graphics-queue
		// submit mutex — is never held by a thread calling Shutdown.
		StopStepWorker();
		// The presenter presents swap chain images and waits on frame-slot
		// semaphores; drain and join it before either is destroyed. It keeps
		// presenting while stopping until the queue is empty.
		StopPresenter();

		if (!s_active && s_cmd_pool == VK_NULL_HANDLE && !s_frame_gen)
		{
			// Still drop borrowed-chain and status state: callers
			// destroy the generated chains right after Shutdown, and
			// a stale adopted pointer or no-headroom flag must not
			// outlive them into the next session.
			s_gen_swap_chains = {};
			s_gen_swap_chain_count = 0;
			s_no_headroom.store(false, std::memory_order_relaxed);
			s_display_fps.store(0.0f, std::memory_order_relaxed);
			return;
		}

		// Everything below is destroyed immediately rather than through PCSX2's deferred path, so
		// the device has to be idle first. FrameGen's destructor idles as well; this covers our
		// own command buffer and semaphores, which it knows nothing about.
		if (s_vk_device != VK_NULL_HANDLE)
			vkDeviceWaitIdle(s_vk_device);

		s_frame_gen.reset();
		s_allocator.reset();
		s_device.reset();
		DestroyResources();

		s_active = false;
		s_multiplier = 1;
		s_gen_swap_chains = {};
		s_gen_swap_chain_count = 0;
		s_performance_requested = false;
		s_fp16_requested = false;
		s_fp16_active.store(false, std::memory_order_relaxed);
		s_flow_scale_percent = 100;
		s_extent = {};
		s_format = VK_FORMAT_UNDEFINED;
		s_frame_index = 0;
		s_vk_device = VK_NULL_HANDLE;
		s_peak_game = {};
		s_captured = false;

		s_display_fps.store(0.0f, std::memory_order_relaxed);
		s_fps_window_start = 0;
		s_fps_real = 0;
		s_fps_generated = 0;
		ResetPacing();
	}

	bool Initialize(VKSwapChain* swap_chain, VKSwapChain* const* gen_swap_chains, size_t gen_chain_count,
		u32 multiplier)
	{
		if (!swap_chain || !g_gs_device || !IsAvailable())
			return false;

		// Time the caller's vkAcquireNextImageKHR too (VKSwapChain's present
		// statistics): the LSFG-side waits measured near zero, so the frame
		// loop's remaining unmeasured block is the real image's acquire.
		// Diagnostics only (slice 4); NoteFramesDisplayed keeps this in
		// step with the log level from then on.
		VKSwapChain::SetPresentStatsEnabled(DiagnosticsEnabled());

		GSDeviceVK* dev = GSDeviceVK::GetInstance();
		if (!dev)
			return false;

		multiplier = std::clamp<u32>(multiplier, 2, 4);
		const u8 flow_scale_percent = std::clamp<u8>(GSConfig.LsfgFlowScale, 25, 100);
		// The swap chain IMAGE size: generated frames are copied into the images, which a 90/270
		// pre-rotation creates with the window's axes swapped.
		const VkExtent2D extent = {swap_chain->GetImageWidth(), swap_chain->GetImageHeight()};
		const VkFormat format = swap_chain->GetTextureFormat();

		// Step 3w: the generated-frame chain is usable only with the
		// main chain's exact geometry and format (the copy, blit and
		// overlay paths assume one extent/format), and with an image
		// to spare beyond the one being presented. Anything else
		// falls back to the single chain; the reads here are
		// build-time constants, safe under a running job like the
		// geometry reads above.
		// N-layer slice 2: adoption is all-or-nothing across
		// multiplier - 1 chains — generated frame i presents through
		// chain i, so each pool carries one generated frame per real
		// frame at any multiplier. One missing or mismatched chain
		// means no split at all; a partial split would break both
		// the pool accounting and the display-slot mapping.
		const size_t wanted_gen_count = multiplier - 1;
		std::array<VKSwapChain*, MAX_GEN_LAYERS> usable_gen_chains = {};
		size_t usable_gen_count = 0;
		if (gen_swap_chains && gen_chain_count >= wanted_gen_count)
		{
			for (size_t i = 0; i < wanted_gen_count; i++)
			{
				VKSwapChain* const chain = gen_swap_chains[i];
				if (!chain || chain->GetImageWidth() != extent.width ||
					chain->GetImageHeight() != extent.height || chain->GetTextureFormat() != format ||
					chain->GetExtraAcquirableImages() < 1)
				{
					usable_gen_count = 0;
					break;
				}
				usable_gen_chains[i] = chain;
				usable_gen_count++;
			}
		}
		const size_t adopted_gen_count = usable_gen_count;
		VKSwapChain* const offered_gen_chain =
			(gen_swap_chains && gen_chain_count >= 1) ? gen_swap_chains[0] : nullptr;

		bool same_gen_chains = adopted_gen_count == s_gen_swap_chain_count;
		for (size_t i = 0; same_gen_chains && i < adopted_gen_count; i++)
			same_gen_chains = usable_gen_chains[i] == s_gen_swap_chains[i];

		if (s_active && extent.width == s_extent.width && extent.height == s_extent.height &&
			format == s_format && multiplier == s_multiplier && same_gen_chains &&
			GSConfig.LsfgPerformance == s_performance_requested && GSConfig.LsfgFp16 == s_fp16_requested &&
			flow_scale_percent == s_flow_scale_percent &&
			s_dll_generation.load(std::memory_order_relaxed) == s_active_dll_generation)
		{
			return true; // idempotent; nothing changed
		}

		// Step 3f: a re-initialisation follows — the unchanged case has
		// already returned above, and the reads up to here (chain geometry
		// and format, the settings, our own state) are all reads the job
		// never writes, so they were safe under a running job. Wait for
		// the job here, immediately before the teardown below, instead of
		// at the top of every present. Shutdown's own drain in
		// StopStepWorker would catch the job anyway; the explicit wait
		// keeps the rule "no job is outstanding when frame-generation
		// state changes" true at the change point itself, not just as a
		// side effect of the stop that follows.
		WaitForStepJobComplete();

		Shutdown();

		// The swap chain must already suit frame generation. GSDeviceVK rebuilds it for that at the
		// start of a present, before it acquires an image (see SwapChainNeedsRebuild). Initialize
		// used to do the rebuild itself, called from EndPresent between recording the present and
		// submitting it: that destroyed the swap chain images, views and semaphores the recording
		// command buffer still used, which crashed the Qualcomm driver in vkEndCommandBuffer and
		// Turnip in its queue submit.
		if (SwapChainNeedsRebuild(swap_chain->GetPresentMode(), swap_chain->GetExtraAcquirableImages(),
				swap_chain->IsSizedForFrameGeneration()))
		{
			return false;
		}

		// Built for frame generation, and the driver still gave no image to spare. Checked before
		// anything is allocated, since every frame asks again; logged once.
		if (swap_chain->GetExtraAcquirableImages() == 0)
		{
			if (!s_no_headroom.exchange(true, std::memory_order_relaxed))
				Console.Error("LSFG: the display cannot spare an image for generated frames.");
			return false;
		}

		s_vk_device = dev->GetDevice();
		s_extent = extent;
		s_format = format;
		s_multiplier = multiplier;
		s_flow_scale_percent = flow_scale_percent;
		s_performance_requested = GSConfig.LsfgPerformance;
		s_fp16_requested = GSConfig.LsfgFp16;

		// ★ ORDER MATTERS, and getting it wrong here is not a compile error.
		//
		// CreateResources allocates the generation images through s_allocator, so the allocator
		// and the device adapter must exist BEFORE it runs. They used to be constructed after it,
		// which dereferenced an empty std::optional and took the GS thread down during boot —
		// long before frame generation would ever have produced a frame, so it looked like an
		// entirely different bug from the one it followed.
		s_device.emplace(dev);

		// The memory model is required by the interpolation shaders and is not core in Vulkan
		// 1.1, so GSDeviceVK requests it as an extension. It also clears the flag when a driver
		// advertises it without really supporting it, which is why this is asked of the DEVICE
		// rather than of vkGetPhysicalDeviceFeatures2 — see the note in LsfgVkCompat.cpp.
		//
		// nullDescriptor is NOT required: the chain binds a cleared dummy image for the
		// previous-level inputs the first gamma/delta instances lack (see LsfgChain.h), which
		// is what makes frame generation reachable on MoltenVK at all.
		//
		// Checked before anything is allocated: there is no point building a chain for a device
		// that cannot run the shaders.
		if (!s_device->IsVulkanMemoryModelSupported())
		{
			Console.Warning("LSFG: device lacks the Vulkan memory model — "
							"frame generation unavailable.");
			s_device.reset();
			s_init_failed.store(true, std::memory_order_relaxed);
			s_vk_device = VK_NULL_HANDLE;
			return false;
		}

		s_allocator.emplace(dev->GetAllocator());

		if (!CreateResources(dev, swap_chain))
		{
			Console.Error("LSFG: failed to create frame-generation resources.");
			DestroyResources();
			s_allocator.reset();
			s_device.reset();
			s_init_failed.store(true, std::memory_order_relaxed);
			s_vk_device = VK_NULL_HANDLE;
			return false;
		}

		s_frame_gen.emplace(*s_allocator, dev);

		s_frame_index = 0;
		s_active = true;
		s_gen_swap_chains = usable_gen_chains;
		s_gen_swap_chain_count = adopted_gen_count;
		s_init_failed.store(false, std::memory_order_relaxed);
		s_no_headroom.store(false, std::memory_order_relaxed);
		s_active_dll_generation = s_dll_generation.load(std::memory_order_relaxed);

		// Step 3z: the display toggle runs exactly while the split is
		// adopted. N-layer slice 3 generalises its slot phase to the
		// multiplier, so x3/x4 generated layers alternate on screen
		// too; the count tells the frontend how many layers to cycle
		// (multiplier - 1). Single-chain fallback leaves every
		// generated layer hidden exactly as before the split. The
		// idempotent return above keeps the previous state, which is
		// the same adoption state; a multiplier switch re-enters here
		// through Shutdown (toggle off, all hidden) and re-enables
		// with the new count.
		SetGenDisplayToggle(s_gen_swap_chain_count > 0,
			static_cast<unsigned>(s_gen_swap_chain_count));
		Console.WriteLn("LSFG: frame generation active (%ux, %ux%u).", multiplier, extent.width, extent.height);
		// Step 3w: which destination the generated frames take is the
		// slice's independent variable, so say it in the log either
		// way — a silent fallback would read as a failed experiment.
		if (s_gen_swap_chain_count > 0)
		{
			Console.WriteLn("[LSFG nlayer] generated frames present through %zu generated chain(s) "
							"(images=%u extra=%u each, display toggle %s).",
				s_gen_swap_chain_count, s_gen_swap_chains[0]->GetImageCount(),
				s_gen_swap_chains[0]->GetExtraAcquirableImages(), "on");
		}
		else if (offered_gen_chain)
		{
			Console.WriteLn("[LSFG nlayer] generated chains not usable (multiplier=%u, offered=%zu, "
							"gen0 %ux%u extra=%u); generated frames stay on the main chain.",
				multiplier, gen_chain_count, offered_gen_chain->GetImageWidth(),
				offered_gen_chain->GetImageHeight(), offered_gen_chain->GetExtraAcquirableImages());
		}
		return true;
	}

	void CaptureGameFrame(VkCommandBuffer cmd, const GameFrame* frame)
	{
		s_captured = false;
		if (!frame || !frame->image || !s_active || !s_capture.image || s_extent.width == 0 || s_extent.height == 0)
			return;

		// Step 2 waited here (bounded) until the previous generation job
		// was done reading s_capture, and through step 3e that was free:
		// the frame-start wait had always drained the job already. Step
		// 3f removed the frame-start wait, which would have made this the
		// effective depth-1 gate — sitting before this frame's submit, so
		// the job and the submit would never overlap and the step would
		// gain nothing. The wait is gone because the job no longer reads
		// anything this function writes: the wrapper consumes s_captured
		// and snapshots the capture extent, draw rectangle and filter at
		// post time (see PresentWithGeneration), so the writes below
		// cannot race it. What remains shared is the capture image's
		// contents, and both submits land on the same queue, so
		// submission order still orders any given pair of accesses (see
		// the barrier note below). If the GS thread laps the job, this
		// blit can be submitted before the job's generation submit and
		// the job samples this frame's capture instead of its own — one
		// frame of interpolation from the neighbouring capture, with the
		// dimensions still the ones it was posted with, and it corrects
		// itself on the next frame. That bounded degradation is the price
		// of the overlap, paid knowingly.

		const s32 game_w = frame->src[2] - frame->src[0];
		const s32 game_h = frame->src[3] - frame->src[1];
		if (game_w <= 0 || game_h <= 0)
			return;

		// The biggest frame seen, shrunk to fit the screen: past the screen's size there is nothing
		// to gain, and following the biggest rather than the current frame avoids rebuilding the
		// passes whenever the game switches resolution.
		s_peak_game.width = std::max(s_peak_game.width, static_cast<u32>(game_w));
		s_peak_game.height = std::max(s_peak_game.height, static_cast<u32>(game_h));
		const float fit = std::min({1.0f, static_cast<float>(s_extent.width) / static_cast<float>(s_peak_game.width),
			static_cast<float>(s_extent.height) / static_cast<float>(s_peak_game.height)});
		const VkExtent2D extent = {std::max(1u, static_cast<u32>(static_cast<float>(s_peak_game.width) * fit)),
			std::max(1u, static_cast<u32>(static_cast<float>(s_peak_game.height) * fit))};

		// The last reader of this image was frame generation, in an earlier submission. A barrier's
		// first scope covers everything earlier in submission order, which orders this write after
		// that read. The old contents are not wanted.
		TransitionImage(cmd, *s_capture.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
			VK_ACCESS_TRANSFER_WRITE_BIT);
		VkImageBlit blit = {};
		blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		blit.srcOffsets[0] = {frame->src[0], frame->src[1], 0};
		blit.srcOffsets[1] = {frame->src[2], frame->src[3], 1};
		blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		blit.dstOffsets[0] = {0, 0, 0};
		blit.dstOffsets[1] = {static_cast<s32>(extent.width), static_cast<s32>(extent.height), 1};
		// A straight copy stays exact; only a frame that has to be scaled is filtered.
		const bool same_size = extent.width == static_cast<u32>(game_w) && extent.height == static_cast<u32>(game_h);
		vkCmdBlitImage(cmd, frame->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, *s_capture.image,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, same_size ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
		// GENERAL, which frame generation's copy at the start of its passes expects.
		TransitionImage(cmd, *s_capture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
			VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);

		s_capture_extent = extent;
		std::copy(std::begin(frame->draw), std::end(frame->draw), s_draw_rect);
		s_draw_linear = frame->linear;
		s_captured = true;
	}

	// --- Decoupled presenter -------------------------------------------------------------
	//
	// vkQueuePresentKHR used to be called from the GS thread, in line, followed
	// immediately by the caller's blocking acquire of the next real image. Per
	// rendered frame the GS thread then waited for display releases in two
	// separate places (the generated frame's acquire, then the next real
	// acquire), and those serial waits quantised the cycle to three refresh
	// slots for two presents: on a 120 Hz panel the total present rate pinned
	// at 120 x 2/3 = 80/s and the game slowed to 67% to match. Measured on
	// device (LSFG diag counters): every generation WAS presented, the acquire
	// never failed -- the cap was the wait structure, not the pipeline.
	//
	// The presents now go to a dedicated thread. It does nothing but call
	// vkQueuePresentKHR in enqueue order, so its waits overlap the GS thread's
	// rendering instead of stacking after it, and the rotation sustains the
	// full refresh rate with the same three FIFO images. Jobs are enqueued
	// only after the generation submit that signals their wait semaphores, so
	// a queued job's semaphore is always signalled or in flight. Shutdown
	// drains the queue by presenting everything left before joining, which
	// keeps every done-semaphore signal consumed exactly once.
	struct PresentJob
	{
		VkSwapchainKHR swapchain = VK_NULL_HANDLE;
		VkSemaphore wait_sem = VK_NULL_HANDLE;
		u32 image_index = 0;
		// Step 3z: the generated layer this present targets, or -1
		// for real frames and single-chain generated frames. The
		// presenter notes the issue time of layer presents so the
		// frontend can phase the hidden toggle; -1 never touches it.
		// N-layer slice 1: only 0 or -1 occur.
		int gen_layer_index = -1;
	};

	std::thread s_presenter_thread;
	std::mutex s_presenter_mutex;
	std::condition_variable s_presenter_cv;
	std::condition_variable s_presenter_drained_cv;
	std::deque<PresentJob> s_presenter_queue;
	bool s_presenter_stop = false;
	bool s_presenter_busy = false;
	VkQueue s_presenter_queue_handle = VK_NULL_HANDLE;
	// Step 3t: presenter pacing. Steps 3r/3s established that the
	// 25 ms frame period is release-latency bound, not hold-time
	// bound: the merged submit still pays three refresh-quantised
	// vending waits, and late acquire (imghold ~0.06 ms) changed
	// nothing. Pool 3 divided by a ~37.5 ms release latency caps
	// presents at ~80/s. What has never been varied is WHEN the
	// presents are issued: the job enqueues generated+real back to
	// back and this loop issued both immediately (presint minimum
	// ~0.00 ms), so both drawables enter the compositor queue in
	// the same instant and their releases bunch up a full latency
	// later, exactly when the next merged submit needs to vend.
	// Pacing issue to a 120 Hz grid (minimum interval below)
	// staggers the two presents by one refresh, so their releases
	// stagger too and one drawable should come back a refresh
	// earlier at vending time.
	//
	// The cost side is the gate's pdrain: it waits for this queue
	// to empty, so holding the second present back can stretch
	// pdrain by up to one interval, serially in the frame cycle.
	// The bet is that the vending wait it buys back (one refresh,
	// ~8.33 ms, inside the merged submit) is larger. The pdrain
	// predicate was deliberately NOT relaxed in step 3t to hide
	// the cost: step 3m's drain-before-submit is a safety
	// condition, and letting a paced present still be
	// outstanding at acquire time reopens a form of the
	// presenter/acquire concurrency step 3n crashed on. On
	// device (Build #57) pacing fixed presint and cut the
	// vending wait, but pdrain absorbed the saving 1:1 and the
	// period did not move, so step 3u took that relaxation as
	// its own step — and it failed on device (Build #58: the
	// ~1 s blocks returned, wsub big=10 per window, production
	// ~6 fps), so the strict predicate was restored. Step 3w
	// then split generated presents onto a second layer/pool
	// (Build #62: period ~19-20 ms, wsub call ~1.2 ms/frame,
	// big=0), leaving this pacing hold — waited out by the
	// strict pdrain at ~17 ms/frame — as the frame cycle's
	// floor. Step 3x therefore retries the one-outstanding
	// relaxation, but only while the two-layer split is in
	// effect; the accounting is recorded at
	// WaitForPendingJobBeforeSubmit. On a single shared pool
	// the strict pdrain remains mandatory.
	//
	// 8.0 ms rather than the exact 8.33 ms refresh: the frontend
	// pins its display link to 120 Hz and no refresh interval is
	// plumbed into this file, and a slightly-under interval keeps
	// sleep overshoot from pushing issue past the next refresh
	// boundary. The sleep is bounded by construction (at most one
	// interval, since the last issue stamp is always in the past),
	// and skipped once stopping, so shutdown drain-by-presenting
	// is not paced. Teardown drains (100 ms bounded and the
	// unbounded swap-chain one) can each absorb at most
	// queue-depth intervals (~64 ms worst case) and always make
	// progress.
	//
	// Step 3y disables the pacing (interval 0). On device
	// (Build #63) the step 3x relaxation was used every frame
	// (pdrain r1 ~= pdrain n) yet the period stayed ~20 ms at
	// ~500 frames per window: the pacing grid itself is the
	// limiter now. An 8.0 ms minimum interval caps issue at
	// 125 presents/s, and 60 fps production needs 120/s, so
	// the grid saturates with no slack for jitter and the
	// cycle settles a present-slot below target. Pacing was a
	// single-pool remedy — staggering releases so vending
	// found a drawable back — and the step 3w two-layer split
	// removed that pressure (wsub call ~1.2 ms/frame), leaving
	// only its issue-rate cap. The machinery stays in place,
	// inert at interval 0 (pace n/tot must read 0), because
	// the display-sync slice may reintroduce a grid for phase
	// alignment between the two layers; if it does, it should
	// pace to the refresh phase, not to a fixed minimum
	// interval that caps throughput.
	constexpr u64 PRESENTER_PACE_INTERVAL_NS = 0;
	u64 s_presenter_last_issue_ns = 0; // presenter thread only

	void PresenterLoop()
	{
		for (;;)
		{
			PresentJob job;
			bool stopping;
			{
				std::unique_lock lock(s_presenter_mutex);
				s_presenter_cv.wait(lock, [] { return s_presenter_stop || !s_presenter_queue.empty(); });
				if (s_presenter_queue.empty())
				{
					if (s_presenter_stop)
						return;
					continue;
				}
				job = s_presenter_queue.front();
				s_presenter_queue.pop_front();
				s_presenter_busy = true;
				stopping = s_presenter_stop;
				s_presenter_drained_cv.notify_all();
			}
			// Step 3t: hold this present to the pacing grid (see
			// PRESENTER_PACE_INTERVAL_NS). Busy stays set across the
			// sleep, so pdrain and the teardown drains see the
			// present as outstanding until it is actually issued.
			// (Step 3u briefly let the gate pass with this pacing
			// present still outstanding on the single shared pool;
			// Build #58 brought the ~1 s blocks back. Step 3x
			// allows it again only under the step 3w two-layer
			// split; the decline and teardown drains stay strict
			// either way. Step 3y sets the interval to 0 — the
			// grid's 125/s issue cap was the period floor at
			// Build #63 — so this hold is inert until a future
			// display-sync slice reintroduces pacing for phase
			// alignment.)
			if (PRESENTER_PACE_INTERVAL_NS != 0 && !stopping && s_presenter_last_issue_ns != 0)
			{
				const u64 earliest_ns = s_presenter_last_issue_ns + PRESENTER_PACE_INTERVAL_NS;
				const u64 now_ns = DiagNowNs();
				if (now_ns < earliest_ns)
				{
					std::this_thread::sleep_until(std::chrono::steady_clock::time_point(
						std::chrono::nanoseconds(earliest_ns)));
					const u64 pace_ns = DiagNowNs() - now_ns;
					s_diag_pace_ns.fetch_add(pace_ns, std::memory_order_relaxed);
					DiagUpdateMax(s_diag_pace_max_ns, pace_ns);
					s_diag_pace_n.fetch_add(1, std::memory_order_relaxed);
				}
			}
			const VkPresentInfoKHR present = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 1,
				&job.wait_sem, 1, &job.swapchain, &job.image_index, nullptr};
			const u64 pres_start = DiagNowNs();
			s_presenter_last_issue_ns = pres_start;
			const VkResult res = vkQueuePresentKHR(s_presenter_queue_handle, &present);
			// Step 3z: stamp generated presents for the display toggle.
			// Issue time, not completion: the tick compares it against
			// refresh boundaries, and a present that lands too late for
			// its slot simply shows a refresh late (visual repeat/skip,
			// never a stall — the toggle never feeds back into here).
			if (job.gen_layer_index >= 0)
				NoteGenPresented(static_cast<unsigned>(job.gen_layer_index));
			const u64 pres_ns = DiagNowNs() - pres_start;
			// Step 3k: present-start intervals. If the GS submit blocks
			// are drawable starvation, the presents feeding the pool
			// should show it here first — bunched starts, then a gap.
			// Step 3k Fix1: folded in after the present, with the rest of
			// the diag, so nothing but the timestamp sits between dequeue
			// and vkQueuePresentKHR; the interval values are unchanged.
			if (s_diag_pres_last_start_ns != 0 && pres_start > s_diag_pres_last_start_ns)
			{
				const u64 int_ns = pres_start - s_diag_pres_last_start_ns;
				s_diag_pres_int_ns.fetch_add(int_ns, std::memory_order_relaxed);
				DiagUpdateMin(s_diag_pres_int_min_ns, int_ns);
				DiagUpdateMax(s_diag_pres_int_max_ns, int_ns);
				s_diag_pres_int_n.fetch_add(1, std::memory_order_relaxed);
			}
			s_diag_pres_last_start_ns = pres_start;
			s_diag_pres_ns.fetch_add(pres_ns, std::memory_order_relaxed);
			DiagUpdateMax(s_diag_pres_max_ns, pres_ns);
			s_diag_pres_n.fetch_add(1, std::memory_order_relaxed);
			DiagNoteBlockEvent(4, pres_ns, pres_start + pres_ns);
			{
				std::lock_guard lock(s_presenter_mutex);
				s_presenter_busy = false;
				s_presenter_drained_cv.notify_all();
			}
			if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR)
				Console.Warning("LSFG presenter: vkQueuePresentKHR failed (%d); frame dropped.",
					static_cast<int>(res));
		}
	}

	// Starts the presenter on first use. Called only from the GS thread, like
	// everything else that touches the stop flag, so no start/stop race exists.
	bool EnsurePresenter(VkQueue queue)
	{
		std::lock_guard lock(s_presenter_mutex);
		s_presenter_queue_handle = queue;
		if (s_presenter_thread.joinable())
			return true;
		s_presenter_stop = false;
		// No try/catch: the core builds with -fno-exceptions, so a failed
		// thread creation cannot be reported this way. A constructed thread
		// is joinable; anything else leaves the presenter down and the caller
		// falls back to presenting in line.
		s_presenter_thread = std::thread(PresenterLoop);
		if (!s_presenter_thread.joinable())
		{
			Console.Error("LSFG presenter: failed to start the presenter thread.");
			return false;
		}
		return true;
	}

	// Bounded queue: the backpressure is also what guarantees a frame slot's
	// done semaphores are waited on before the slot cycles round and they are
	// signalled again.
	bool EnqueuePresent(const PresentJob& job)
	{
		const u64 enqwait_start = DiagNowNs();
		bool enqueued;
		{
			std::unique_lock lock(s_presenter_mutex);
			s_presenter_drained_cv.wait(lock, [] { return s_presenter_stop || s_presenter_queue.size() < 8; });
			enqueued = !s_presenter_stop;
			if (enqueued)
			{
				s_presenter_queue.push_back(job);
				s_presenter_cv.notify_one();
			}
		}
		// Step 3k Fix1: the diag note (which takes the blocks mutex)
		// runs after the presenter mutex is released, so no diag lock
		// is ever nested inside a functional lock.
		const u64 enqwait_ns = DiagNowNs() - enqwait_start;
		s_diag_enqwait_ns.fetch_add(enqwait_ns, std::memory_order_relaxed);
		DiagNoteBlockEvent(12, enqwait_ns, enqwait_start + enqwait_ns);
		return enqueued;
	}

	// Wait until every queued present has been issued. Used on the paths
	// that leave the generation sequence (the declines), so a present issued
	// outside the presenter queue can never overtake or run concurrently
	// with a queued generated present. Step 3b kept the drains where they
	// were even though a decline's own present now uses the queue too: the
	// paths' timing is unchanged, and the queue is empty when the frame
	// changes hands.
	void DrainPresenter()
	{
		// Step 3k: timed for the blocks line. The 100 ms bound means a
		// drain can never be the ~1 s block by itself, but a window of
		// back-to-back drains would show up here as repeated events.
		const u64 drain_start = DiagNowNs();
		{
			std::unique_lock lock(s_presenter_mutex);
			s_presenter_drained_cv.wait_for(lock, std::chrono::milliseconds(100),
				[] { return s_presenter_queue.empty() && !s_presenter_busy; });
		}
		const u64 drain_ns = DiagNowNs() - drain_start;
		DiagNoteBlockEvent(11, drain_ns, drain_start + drain_ns);
	}

	// Presents everything still queued (the loop keeps working while stopping
	// until the queue is empty), then joins. Shutdown only.
	void StopPresenter()
	{
		{
			std::lock_guard lock(s_presenter_mutex);
			s_presenter_stop = true;
		}
		s_presenter_cv.notify_all();
		s_presenter_drained_cv.notify_all();
		if (s_presenter_thread.joinable())
			s_presenter_thread.join();
	}

	// --- Step worker (careful decoupling, step 1) --------------------------------
	// A single worker thread that runs std::function tasks posted by the GS
	// thread. Step 1 posts the WHOLE generation body and the GS thread waits
	// for it to finish: zero pipelining, zero reordering — the only change
	// versus the last stable build is WHICH thread executes the body. If
	// this build loses the device, the body itself is not thread-safe and
	// the hunt narrows to what it touches; if it is stable, later steps add
	// pipelining one piece at a time.
	std::thread s_step_thread;
	std::mutex s_step_mutex;
	// Step 3a: serialises vkQueueSubmit on the graphics queue between the GS thread
	// (GSDeviceVK::SubmitCommandBuffer) and this step worker (the generation submit in
	// PresentWithGenerationImpl). Vulkan requires external synchronisation for queue access;
	// it was landed while the GS thread still waited for the job before it could submit
	// again, so the two submits could never overlap and the lock was uncontended. Since
	// step 3f the submits can overlap (the non-present ones still do; the present
	// path is serialised again by the step 3l/3m pre-submit gate, restored by
	// step 3o after step 3n crashed without its job wait), and this lock is what
	// makes the overlapping cases safe. Never held across the
	// step wait (the GS thread locks it only around its own submit, the worker only around
	// its own), so it cannot deadlock against s_step_mutex.
	std::mutex s_graphics_queue_submit_mutex;
	std::condition_variable s_step_cv;
	std::function<bool()> s_step_task;
	// True when no job is outstanding — including before the first job was
	// ever posted — so WaitForStepJobComplete (below) is a no-op until a
	// job exists.
	bool s_step_done = true;
	bool s_step_result = false;
	bool s_step_stop = false;
	// Step 3e: when the outstanding job was posted (DiagNowNs clock), set by
	// the wrapper under s_step_mutex alongside the task itself; zero when
	// no job has been posted. The worker reads its copy under the same lock
	// when it takes the task, so the pair can never be mixed up.
	u64 s_step_posted_ns = 0;

	// Step 3r: the deferred GS submission (see DeferredGsSubmit in the
	// header). The stash is written and consumed on the GS thread
	// around one PresentWithGeneration call, so it needs no lock; the
	// outstanding flag is what WaitForDeferredJob reads from the GS
	// thread while the worker owns the job.
	DeferredGsSubmit s_pending_deferred;
	bool s_pending_deferred_valid = false;
	std::atomic<bool> s_deferred_job_outstanding{false};

	void StepWorkerLoop()
	{
		for (;;)
		{
			std::function<bool()> task;
			u64 posted_ns = 0;
			{
				std::unique_lock lock(s_step_mutex);
				s_step_cv.wait(lock, [] { return s_step_stop || s_step_task != nullptr; });
				if (!s_step_task)
				{
					if (s_step_stop)
						return;
					continue;
				}
				task = std::move(s_step_task);
				s_step_task = nullptr;
				posted_ns = s_step_posted_ns;
			}
			// Step 3o: post-to-pickup delay, split out of the job
			// latency below. If this is large, the job starts late and
			// the gate wait is partly scheduling, not job length.
			if (posted_ns != 0)
			{
				const u64 pickup_ns = DiagNowNs() - posted_ns;
				s_diag_cyc_pickup_ns += pickup_ns;
				if (pickup_ns > s_diag_cyc_pickup_max_ns)
					s_diag_cyc_pickup_max_ns = pickup_ns;
			}
			const bool result = task();
			// Step 3e: the job's post-to-completion latency. It covers
			// everything the job does (slot wait, generation, its presents'
			// enqueue) plus any delay before the worker picked the task
			// up; the pieces inside it are in the waits line.
			if (posted_ns != 0)
			{
				const u64 latency_ns = DiagNowNs() - posted_ns;
				s_diag_job_ns += latency_ns;
				if (latency_ns > s_diag_job_max_ns)
					s_diag_job_max_ns = latency_ns;
				s_diag_job_count++;
			}
			{
				std::lock_guard lock(s_step_mutex);
				s_step_result = result;
				s_step_done = true;
			}
			s_step_cv.notify_all();
		}
	}

	bool EnsureStepWorker()
	{
		std::lock_guard lock(s_step_mutex);
		if (s_step_thread.joinable())
			return true;
		s_step_stop = false;
		// No try/catch: the core builds with -fno-exceptions (same pattern
		// as EnsurePresenter). A constructed thread is joinable; anything
		// else leaves the worker down and the caller runs in line.
		s_step_thread = std::thread(StepWorkerLoop);
		return s_step_thread.joinable();
	}

	void StopStepWorker()
	{
		{
			std::lock_guard lock(s_step_mutex);
			if (!s_step_thread.joinable())
				return;
			s_step_stop = true;
		}
		s_step_cv.notify_all();
		s_step_thread.join();
	}

	// Step 3c: the unbounded step wait, for the places that must not
	// proceed while a job is outstanding: the depth-1 gate in
	// PresentWithGeneration (a second post into the single task slot
	// would overwrite the first), WaitForPendingJob (teardown must not
	// overtake the job), and Initialize's re-initialisation point. The
	// job's own waits are all bounded — slot fence,
	// acquires, presenter backpressure against a thread that always
	// drains — so this returns unless the worker itself is wedged, in
	// which case proceeding would be strictly worse. (Step 2's bounded
	// 250ms form guarded CaptureGameFrame's overwrite of s_capture; step
	// 3f retired it when the capture state moved into the post-time
	// snapshots and the overwrite stopped racing the job — see
	// CaptureGameFrame.)
	void WaitForStepJobComplete()
	{
		// Step 3k: timed for the blocks line. pwg totals already bound
		// this wait in the steady state, but a >50 ms gate wait listed
		// by start time is what separates "the job was slow" from
		// "the GS thread was slow before it ever posted".
		const u64 gate_start = DiagNowNs();
		{
			std::unique_lock lock(s_step_mutex);
			s_step_cv.wait(lock, [] { return s_step_done; });
		}
		const u64 gate_ns = DiagNowNs() - gate_start;
		DiagNoteBlockEvent(13, gate_ns, gate_start + gate_ns);
	}

	bool ShouldDeferPresentSubmit(VKSwapChain* swap_chain, bool frame_has_new_content)
	{
		// Step 3r: exactly the conditions under which the wrapper is
		// guaranteed to take the frame (active, geometry match, images
		// to generate into), plus new content — a no-content frame's
		// job only declines, and deferring its submission would buy
		// nothing. Decided on the GS thread after the pre-submit gate,
		// so the previous job is complete and s_active / s_extent
		// cannot move under the decision.
		return s_active && s_frame_gen && swap_chain && frame_has_new_content && !s_gen_images.empty() &&
			swap_chain->GetImageWidth() == s_extent.width && swap_chain->GetImageHeight() == s_extent.height;
	}

	void NoteDeferredGsSubmit(const DeferredGsSubmit& deferred)
	{
		s_pending_deferred = deferred;
		s_pending_deferred_valid = deferred.command_buffer_count > 0;
	}

	bool TakePendingDeferredGsSubmit(DeferredGsSubmit* out)
	{
		if (!s_pending_deferred_valid)
			return false;
		if (out)
			*out = s_pending_deferred;
		s_pending_deferred_valid = false;
		s_pending_deferred = {};
		return true;
	}

	void WaitForDeferredJob()
	{
		// Step 3r: a non-present GS submit must not overtake the
		// merged submit on the queue. Only deferred jobs carry GS
		// work the GS thread has not submitted itself, so only they
		// are waited for here; the ordinary job overlap is untouched.
		if (s_deferred_job_outstanding.load(std::memory_order_acquire))
			WaitForStepJobComplete();
	}

	void DiagNoteCallerTimes(double submit_ms, double pwg_ms, double acquire_ms, double fence_ms)
	{
		if (!DiagnosticsEnabled())
			return;
		s_diag_submit_ns.fetch_add(static_cast<u64>(submit_ms * 1e6), std::memory_order_relaxed);
		s_diag_pwg_ns.fetch_add(static_cast<u64>(pwg_ms * 1e6), std::memory_order_relaxed);
		s_diag_cacq_ns.fetch_add(static_cast<u64>(acquire_ms * 1e6), std::memory_order_relaxed);
		s_diag_fence_ns.fetch_add(static_cast<u64>(fence_ms * 1e6), std::memory_order_relaxed);
		// Step 3k: a fence wait is one of the unbounded waits the audit
		// could not clear from totals alone; list it if it ever blocks.
		DiagNoteBlockEvent(7, static_cast<u64>(fence_ms * 1e6), DiagNowNs());
	}

	void DiagNoteBeginPresent(double total_ms, double update_fg_ms, double acquire_ms)
	{
		if (!DiagnosticsEnabled())
			return;
		s_diag_begin_ns.fetch_add(static_cast<u64>(total_ms * 1e6), std::memory_order_relaxed);
		s_diag_ufg_ns.fetch_add(static_cast<u64>(update_fg_ms * 1e6), std::memory_order_relaxed);
		s_diag_bacq_ns.fetch_add(static_cast<u64>(acquire_ms * 1e6), std::memory_order_relaxed);
		DiagUpdateMax(s_diag_bacq_max_ns, static_cast<u64>(acquire_ms * 1e6));
	}

	void DiagNoteSubmitPresent(double record_ms, double total_ms)
	{
		if (!DiagnosticsEnabled())
			return;
		s_diag_rec_ns.fetch_add(static_cast<u64>(record_ms * 1e6), std::memory_order_relaxed);
		s_diag_submitfn_ns.fetch_add(static_cast<u64>(total_ms * 1e6), std::memory_order_relaxed);
		// Step 3k: maxima beside the totals, so the recording interval
		// can be cleared (or indicted) per call, not just per window.
		DiagUpdateMax(s_diag_rec_max_ns, static_cast<u64>(record_ms * 1e6));
		DiagUpdateMax(s_diag_submitfn_max_ns, static_cast<u64>(total_ms * 1e6));
	}

	// Step 3k: see GSLsfg.h. The split is the point: lock is time spent
	// waiting for the worker's submit to finish, call is time inside
	// vkQueueSubmit itself, where MoltenVK encodes the command buffer
	// and materialises the swap chain drawable.
	void DiagNoteGsSubmit(double lock_ms, double call_ms)
	{
		const u64 lock_ns = static_cast<u64>(lock_ms * 1e6);
		const u64 call_ns = static_cast<u64>(call_ms * 1e6);
		if (!DiagnosticsEnabled())
		{
			// The one count the always-on anomaly summary needs.
			if (call_ns > 50ull * 1000 * 1000)
				s_diag_gs_call_big.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		const u64 now_ns = DiagNowNs();
		DiagEpochNs(now_ns);
		s_diag_gs_lock_ns.fetch_add(lock_ns, std::memory_order_relaxed);
		DiagUpdateMax(s_diag_gs_lock_max_ns, lock_ns);
		s_diag_gs_call_ns.fetch_add(call_ns, std::memory_order_relaxed);
		DiagUpdateMax(s_diag_gs_call_max_ns, call_ns);
		s_diag_gs_submit_n.fetch_add(1, std::memory_order_relaxed);
		if (call_ns > 50ull * 1000 * 1000)
			s_diag_gs_call_big.fetch_add(1, std::memory_order_relaxed);
		DiagNoteBlockEvent(1, lock_ns, now_ns > call_ns ? now_ns - call_ns : now_ns);
		DiagNoteBlockEvent(0, call_ns, now_ns);
		// Step 3o: how long this frame's swap chain image was held
		// before the submit call started materialising its drawable.
		// The acquire stamp is the last real vkAcquireNextImageKHR
		// (DiagNoteImageAcquired); the call start is reconstructed
		// from the note time minus the call duration. A stamp older
		// than a second is stale (decline stretches, pauses) and is
		// not counted.
		const u64 acq_ns = s_diag_cyc_acq_ns.load(std::memory_order_relaxed);
		const u64 call_start_ns = now_ns > call_ns ? now_ns - call_ns : now_ns;
		if (acq_ns != 0 && call_start_ns > acq_ns &&
			call_start_ns - acq_ns <= 1000ull * 1000 * 1000)
		{
			const u64 imghold_ns = call_start_ns - acq_ns;
			s_diag_cyc_imghold_ns.fetch_add(imghold_ns, std::memory_order_relaxed);
			DiagUpdateMax(s_diag_cyc_imghold_max_ns, imghold_ns);
			s_diag_cyc_imghold_n.fetch_add(1, std::memory_order_relaxed);
		}
	}

	// Step 3o: see GSLsfg.h.
	void DiagNotePresentSubmitShape(u32 command_buffer_count, u32 signal_semaphore_count)
	{
		if (!DiagnosticsEnabled())
			return;
		if (command_buffer_count >= 2)
			s_diag_cyc_cb2_n.fetch_add(1, std::memory_order_relaxed);
		else
			s_diag_cyc_cb1_n.fetch_add(1, std::memory_order_relaxed);
		if (signal_semaphore_count >= 2)
			s_diag_cyc_spinsig_n.fetch_add(1, std::memory_order_relaxed);
	}

	// Step 3o: see GSLsfg.h.
	void DiagNoteFenceWait(double wait_ms, double age_ms)
	{
		if (!DiagnosticsEnabled())
			return;
		const u64 wait_ns = static_cast<u64>(wait_ms * 1e6);
		s_diag_cyc_fence_ns.fetch_add(wait_ns, std::memory_order_relaxed);
		DiagUpdateMax(s_diag_cyc_fence_max_ns, wait_ns);
		s_diag_cyc_fence_n.fetch_add(1, std::memory_order_relaxed);
		if (age_ms >= 0.0)
		{
			const u64 age_ns = static_cast<u64>(age_ms * 1e6);
			s_diag_cyc_fage_ns.fetch_add(age_ns, std::memory_order_relaxed);
			DiagUpdateMax(s_diag_cyc_fage_max_ns, age_ns);
			s_diag_cyc_fage_n.fetch_add(1, std::memory_order_relaxed);
		}
	}

	// Step 3o: see GSLsfg.h.
	void DiagNoteImageAcquired()
	{
		if (!DiagnosticsEnabled())
			return;
		s_diag_cyc_acq_ns.store(DiagNowNs(), std::memory_order_relaxed);
	}

	void DiagNoteGsAcquire(double acquire_ms)
	{
		if (!DiagnosticsEnabled())
			return;
		const u64 acq_ns = static_cast<u64>(acquire_ms * 1e6);
		s_diag_gs_acq_ns.fetch_add(acq_ns, std::memory_order_relaxed);
		DiagUpdateMax(s_diag_gs_acq_max_ns, acq_ns);
		s_diag_gs_acq_n.fetch_add(1, std::memory_order_relaxed);
		DiagNoteBlockEvent(5, acq_ns, DiagNowNs());
	}

	void DiagNoteBlock(u32 kind, double ms)
	{
		DiagNoteBlockEvent(static_cast<u8>(kind), static_cast<u64>(ms * 1e6), DiagNowNs());
	}

	void WaitForPendingJob()
	{
		// Called by GSDeviceVK at the points that change state under a
		// possibly-running job: UpdateFrameGeneration()'s shutdown and
		// swap-chain-rebuild paths, and DoBeginPresent()'s resize/surface
		// recovery. Since step 3c a job from the previous frame may still
		// be running on the step worker; it has to be finished before the
		// state it uses goes away. (Shutdown does not rely on this:
		// StopStepWorker drains on its own. Initialize() does not call
		// this either: its re-initialisation point waits on
		// WaitForStepJobComplete directly.)
		WaitForStepJobComplete();
	}

	// Step 3l: see GSLsfg.h. The wait itself is the same unbounded
	// step wait as everywhere else — the job's own waits are bounded
	// (slot fence, acquires, presenter backpressure against a thread
	// that always drains), and the caller holds no lock the worker
	// needs: GSDeviceVK calls this before taking the graphics-queue
	// submit mutex, and the acquire mutex is not held here either, so
	// no cycle exists. Only the timing accumulation is new: the
	// blockdiag gate fields count this call site alone, so their
	// total is the per-frame cost of the restored backpressure (the
	// >50 ms gatewait block events still come from inside
	// WaitForStepJobComplete, shared with the other gates).
	//
	// Step 3m: the job wait alone did not move the block. On device
	// (Build #49) the gate barely waited at all (tot 32-329 ms per
	// window, max ~17 ms — the job finishes during this frame's
	// production) and the GS submit still blocked ~1 s about ten
	// times per window, with the worker submit clean. So even with
	// the job complete and at most one job outstanding, all three
	// drawables can be held when the GS submit materialises its
	// own: one on screen, the rest behind presents the presenter
	// has issued (or still holds queued) whose drawables the
	// compositor has not released yet, and the one this submit is
	// about to consume. This step therefore also drains the
	// presenter queue at the same point, so the submit runs only
	// once every queued present has actually been issued through
	// vkQueuePresentKHR. The drain comes after the job wait for
	// the same reason as in DrainPresenterForSwapChainTeardown:
	// the worker is the only other thread that enqueues presents,
	// so once the job is complete the queue can only shrink (the
	// GS thread, the remaining enqueuer, is the one waiting here).
	//
	// The drain is bounded at 100 ms, like the decline paths'
	// DrainPresenter, rather than unbounded like the teardown
	// drain. The presenter always makes progress — it holds the
	// presenter mutex only to dequeue and to clear busy, presents
	// outside the lock, and every queued present waits on a
	// semaphore an already-issued submit signals (the completed
	// job's done semaphores, or the previous frame's
	// render-finished) — and the present call itself measures
	// presmax ~0.1 ms with at most eight presents queued, so
	// 100 ms is orders of magnitude of headroom. The bound exists
	// so a wedged presenter degrades to step 3l behaviour (the
	// submit may block as before, no worse) instead of hanging
	// the GS thread outright; the pdrain tmo counter records
	// every give-up, so a window with tmo > 0 is known not to
	// have tested the hypothesis. No deadlock: the caller holds
	// neither the submit mutex nor the acquire mutex, and the
	// presenter mutex is released for the duration of the CV wait.
	//
	// Step 3m on device (Build #50) confirmed the hypothesis:
	// with the drain in place the ~1 s blocks vanished entirely
	// (gscall/wcall big=0, blocks n=0), production recovered to
	// ~37-41 fps with presented ~= frames, and pdrain itself
	// barely waited (tot 21-37 ms per window, max 0.4 ms,
	// tmo=0). What remained as a real per-frame cost was the
	// step 3l job wait in front of the drain: gate tot
	// 2.5-3.2 s per window, ~6-8 ms per frame of the 25 ms
	// frame period.
	//
	// Step 3n removed the job wait, keeping only the drain, and
	// crashed on device (Build #51): the GS thread faulted in
	// vkAcquireNextImageKHR -> MVKSwapchain::acquireNextImage ->
	// MVKPresentableSwapchainImage::acquireAndSignalWhenAvailable
	// -> objc_release (EXC_BAD_ACCESS). With the job still
	// running, the worker's presents and copies race the GS
	// thread's acquire and MoltenVK's drawable lifecycle breaks
	// — the serialisation this gate provides is load-bearing
	// for safety, not only for the drawable cycle. (The crash
	// is in the acquire, which the depth-1 post gate and the
	// AcquireMutex already serialised against the worker's own
	// acquires; what was NOT serialised in step 3n is the
	// worker's present/copy activity against the GS acquire.)
	//
	// Step 3o therefore restores this gate to its step 3m form
	// (job wait, then drain) and adds measurement instead of
	// another structural change: the "LSFG cycle:" line
	// decomposes the 25 ms period (submit shape, runway,
	// image hold, fence wait/age, job segments) so the next
	// step attacks the segment that actually owns it. The
	// runway stamp is consumed here, at gate entry: post to
	// gate entry is the GS production that overlapped the job.
	//
	// Step 3t paced presenter issue to a 120 Hz grid and the
	// mechanism confirmed on device (Build #57): presint minimum
	// 8.02-8.09 ms, merged-submit vending wait (wsub call) down
	// from ~24.5 to ~15.0 ms per frame — but pdrain grew to
	// ~9.6 ms per frame waiting out the pacing hold, and the
	// period stayed 25.0 ms. The wait moved 1:1 from the submit
	// into this gate.
	//
	// Step 3u tried to collect that saving by relaxing ONLY
	// this gate's drain predicate to pass with at most one
	// present still outstanding (the pacing one), job wait
	// unchanged. The accounting argued it differed in kind from
	// step 3n's crash (worker idle at the gate, the single
	// outstanding operation one vkQueuePresentKHR of an
	// already-submitted image, drawable holders still three).
	// On device (Build #58) it failed anyway: the ~1 s blocks
	// returned (wsub big=10 per window) and production
	// collapsed to ~6 fps. Letting the acquire and the next
	// merged submit run while a present is still outstanding
	// reopens the circular wait step 3m's drain closed, even
	// with the worker idle. The strict empty-and-not-busy
	// predicate was therefore restored; on a single shared
	// pool it is mandatory, here as on the decline and
	// teardown drains.
	//
	// Step 3w changed the pool accounting underneath this
	// gate: generated presents go through a second layer with
	// its own three-drawable pool, so each pool carries one
	// present per frame plus the displayed drawable — two
	// holders against a pool of three, one drawable of slack
	// per layer, where the single chain had two presents per
	// frame plus the displayed one and zero slack. On device
	// (Build #62) production rose to ~50-53 fps (period
	// ~19-20 ms, wsub call ~1.2 ms/frame, big=0) and the
	// remaining serial cost is this gate waiting out the
	// pacing grid: pdrain ~17 ms/frame, pace ~17 ms/frame,
	// job wait only ~1.5 ms/frame. Two paced presents per
	// frame at an 8.0 ms grid are the period floor while the
	// gate waits for both to issue.
	//
	// Step 3x (two-layer slice d) therefore retries step
	// 3u's minimal relaxation — this gate only, job wait
	// unchanged, pass with at most one present outstanding —
	// but ONLY while the two-layer split is actually in
	// effect (second chain accepted, x2, geometry matching,
	// the same conditions the job uses to pick its
	// destination chain). The single-chain fallback keeps
	// the strict predicate, because that is exactly the
	// zero-slack accounting step 3u died on. The decline
	// DrainPresenter and the teardown drain keep the strict
	// predicate unconditionally, so no decline present can
	// overtake a queued one and no chain is destroyed with
	// a present outstanding.
	//
	// Holder accounting with one present outstanding,
	// whichever chain it belongs to: that chain holds the
	// displayed drawable, the outstanding present's drawable
	// and the image this frame is about to acquire/submit —
	// three, the pool size, never more; the other chain
	// holds displayed plus its new image — two. The
	// outstanding present issues within one pacing interval
	// (<= 8.0 ms) while the GS thread records this frame, so
	// by submit time its drawable is back in circulation
	// with the per-layer slack step 3w bought. What step 3u
	// lacked was that slack: both presents and the displayed
	// drawable shared one pool, the next frame needed two
	// more images from the same pool, and the compositor/
	// MoltenVK evidently retains one drawable beyond the
	// naive count, so the submit vended into the 1 s
	// nextDrawable timeout. Here each pool is asked for one
	// image per frame and the extra retention fits in the
	// slack.
	//
	// Boundedness and order: the gate passes with at most
	// one outstanding, the depth-1 job it precedes enqueues
	// at most two presents (generated, then real), so at
	// most three are ever outstanding and the next gate
	// re-imposes the bound — the queue cannot grow without
	// limit, and the EnqueuePresent bound of eight is never
	// approached. Presents still issue strictly in enqueue
	// order from the single presenter thread; passing the
	// gate early only overlaps GS recording/acquire with the
	// pacing hold, it does not reorder issue. The worker is
	// idle at the gate (job wait first, unchanged), so the
	// step 3n concurrency — worker copies/presents racing
	// the GS acquire — is not reopened; the only concurrent
	// operation is one vkQueuePresentKHR of an
	// already-submitted image, on whichever chain, while the
	// GS thread acquires on the main chain.
	//
	// The blockdiag pdrain r1 field counts passes that used
	// the relaxation (exactly one outstanding at the pass);
	// r1 ~= pdrain n with pdrain tot ~= 0 is the signature
	// that the gate passes early every frame. If big blocks
	// or a crash return, the relaxation comes back out and
	// the next lever is shortening the pacing interval
	// instead.
	void WaitForPendingJobBeforeSubmit()
	{
		const u64 gate_entry_ns = DiagNowNs();
		const u64 post_ns = s_diag_cyc_post_ns.exchange(0, std::memory_order_relaxed);
		if (post_ns != 0 && gate_entry_ns > post_ns &&
			gate_entry_ns - post_ns <= 1000ull * 1000 * 1000)
		{
			const u64 runway_ns = gate_entry_ns - post_ns;
			s_diag_cyc_runway_ns.fetch_add(runway_ns, std::memory_order_relaxed);
			DiagUpdateMax(s_diag_cyc_runway_max_ns, runway_ns);
			s_diag_cyc_runway_n.fetch_add(1, std::memory_order_relaxed);
		}
		WaitForStepJobComplete();
		const u64 gate_ns = DiagNowNs() - gate_entry_ns;
		s_diag_gate_ns.fetch_add(gate_ns, std::memory_order_relaxed);
		DiagUpdateMax(s_diag_gate_max_ns, gate_ns);
		s_diag_gate_n.fetch_add(1, std::memory_order_relaxed);

		const u64 pdrain_start = DiagNowNs();
		// Step 3x: one outstanding present may pass, but only
		// under the layer split (see the accounting above).
		// N-layer slice 2: the condition is the split itself, at
		// any multiplier — one outstanding present holds at most
		// one extra drawable on whichever chain it targets, and
		// every pool keeps its one-image slack. The conditions
		// mirror the job's destination-chain choice, so a
		// geometry-mismatched generated chain — where generated
		// presents fall back to the shared pool — keeps the
		// strict predicate step 3u proved mandatory there.
		const size_t outstanding_limit = SplitAdopted() ? 1 : 0;
		bool drained;
		size_t outstanding_at_pass = 0;
		{
			std::unique_lock lock(s_presenter_mutex);
			drained = s_presenter_drained_cv.wait_for(lock, std::chrono::milliseconds(100),
				[outstanding_limit] {
					return s_presenter_queue.size() + (s_presenter_busy ? 1 : 0) <= outstanding_limit;
				});
			outstanding_at_pass = s_presenter_queue.size() + (s_presenter_busy ? 1 : 0);
		}
		const u64 pdrain_ns = DiagNowNs() - pdrain_start;
		s_diag_pdrain_ns.fetch_add(pdrain_ns, std::memory_order_relaxed);
		DiagUpdateMax(s_diag_pdrain_max_ns, pdrain_ns);
		s_diag_pdrain_n.fetch_add(1, std::memory_order_relaxed);
		if (drained && outstanding_at_pass == 1)
			s_diag_pdrain_r1_n.fetch_add(1, std::memory_order_relaxed);
		if (!drained)
			s_diag_pdrain_tmo.fetch_add(1, std::memory_order_relaxed);
		DiagNoteBlockEvent(11, pdrain_ns, pdrain_start + pdrain_ns);
	}

	// Step 3k Fix1: see GSLsfg.h. The job wait comes first because the
	// worker is the only other thread that enqueues presents: draining
	// the queue while a job could still enqueue into it would leave
	// exactly the stale-swapchain present this exists to prevent. The
	// drain itself is unbounded, unlike the decline paths'
	// DrainPresenter: a present that is merely slow (drawable wait)
	// must finish before its swap chain is destroyed, however long
	// that takes, and the presenter always makes progress — its wait
	// semaphores are signalled by submits that have already been
	// issued once the job above has completed.
	void DrainPresenterForSwapChainTeardown()
	{
		WaitForStepJobComplete();
		const u64 drain_start = DiagNowNs();
		{
			std::unique_lock lock(s_presenter_mutex);
			s_presenter_drained_cv.wait(lock,
				[] { return s_presenter_queue.empty() && !s_presenter_busy; });
		}
		const u64 drain_ns = DiagNowNs() - drain_start;
		DiagNoteBlockEvent(11, drain_ns, drain_start + drain_ns);
	}

	// Step 3a: the graphics-queue submit mutex, shared with GSDeviceVK (see GSLsfg.h).
	std::mutex& GetGraphicsQueueSubmitMutex() { return s_graphics_queue_submit_mutex; }

	// Step 3r: submit a deferred GS submission on its own, exactly as
	// the GS thread would have (wait image-available, signal
	// render-finished, the frame resource's fence), for the job's
	// decline paths: generation did not run, but the deferred frame
	// still has to be submitted and presented exactly once, and the
	// decline present below waits on render-finished. When the slot
	// fence was already reset for this job, a trailing empty submit
	// signals it, queue order putting it after the GS work; without
	// that the slot would wait on an unsignalled fence forever. If the
	// submission itself fails, an empty submit signals render-finished
	// and the fence instead, so the decline present cannot hang on a
	// semaphore nobody will signal (the frame's contents are lost for
	// one frame, which is the device-error degradation either way).
	void SubmitDeferredGsAlone(const DeferredGsSubmit& deferred, VkSemaphore render_finished, VkFence slot_fence)
	{
		if (deferred.command_buffer_count == 0)
			return;
		const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		VkSubmitInfo submit = {};
		submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submit.waitSemaphoreCount = 1;
		submit.pWaitSemaphores = &deferred.image_available;
		submit.pWaitDstStageMask = &wait_stage;
		submit.commandBufferCount = deferred.command_buffer_count;
		submit.pCommandBuffers = deferred.command_buffers;
		submit.signalSemaphoreCount = 1;
		submit.pSignalSemaphores = &render_finished;
		VkSubmitInfo empty = {};
		empty.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		std::unique_lock lock(s_graphics_queue_submit_mutex);
		VkQueue queue = GSDeviceVK::GetInstance()->GetGraphicsQueue();
		if (vkQueueSubmit(queue, 1, &submit, deferred.fence) != VK_SUCCESS)
		{
			empty.signalSemaphoreCount = 1;
			empty.pSignalSemaphores = &render_finished;
			vkQueueSubmit(queue, 1, &empty, deferred.fence);
			empty.signalSemaphoreCount = 0;
			empty.pSignalSemaphores = nullptr;
		}
		if (slot_fence != VK_NULL_HANDLE &&
			vkQueueSubmit(queue, 1, &empty, slot_fence) != VK_SUCCESS)
		{
			// The slot fence will never signal; latch the failure so
			// frame generation stops instead of declining on this
			// slot's wait every frame.
			Console.Error("LSFG: empty submit failed; frame generation turned off.");
			s_init_failed.store(true, std::memory_order_relaxed);
		}
	}

	// Step 3r: the merged submit itself failed, so the GS buffers were
	// never submitted and render-finished was never signalled. Signal
	// it (and both fences) with empty submits so the decline present
	// and every later fence wait proceed; resubmitting the buffers
	// after a failed submit is not attempted.
	void SignalDeferredDecline(const DeferredGsSubmit& deferred, VkSemaphore render_finished, VkFence slot_fence)
	{
		if (deferred.command_buffer_count == 0)
			return;
		VkSubmitInfo empty = {};
		empty.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		empty.signalSemaphoreCount = 1;
		empty.pSignalSemaphores = &render_finished;
		std::unique_lock lock(s_graphics_queue_submit_mutex);
		VkQueue queue = GSDeviceVK::GetInstance()->GetGraphicsQueue();
		bool ok = vkQueueSubmit(queue, 1, &empty, deferred.fence) == VK_SUCCESS;
		if (slot_fence != VK_NULL_HANDLE)
		{
			empty.signalSemaphoreCount = 0;
			empty.pSignalSemaphores = nullptr;
			ok = (vkQueueSubmit(queue, 1, &empty, slot_fence) == VK_SUCCESS) && ok;
		}
		if (!ok)
		{
			Console.Error("LSFG: empty submit failed; frame generation turned off.");
			s_init_failed.store(true, std::memory_order_relaxed);
		}
	}

	// Step 3b: present the real frame on a decline path, through the same
	// mechanism the success path uses for its real frame (step 5 there): the
	// presenter queue, falling back to a direct present when the presenter
	// is stopping. The one difference is the wait semaphore. No generation
	// submit ran on a decline, so nothing signals a slot done-semaphore;
	// the present waits on the caller's render-finished semaphore itself,
	// which is what consumes it — exactly once, as on every other path.
	// EnsurePresenter runs first because a session whose early frames all
	// decline (boot screens, a long pause) can get here before the success
	// path ever started the presenter: an enqueue into a presenter that is
	// not running would sit in the queue until shutdown, and the queue's
	// backpressure would wedge the worker eight frames later.
	void PresentRealFrameOnDecline(VkQueue present_queue, VKSwapChain* swap_chain, VkSemaphore render_finished,
		u32 real_index)
	{
		if (EnsurePresenter(present_queue) &&
			EnqueuePresent({swap_chain->GetSwapChain(), render_finished, real_index}))
			return;
		const VkPresentInfoKHR present = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 1,
			&render_finished, 1, swap_chain->GetSwapChainPtr(), &real_index, nullptr};
		vkQueuePresentKHR(present_queue, &present);
	}

	bool PresentWithGenerationImpl(VkQueue present_queue, VKSwapChain* swap_chain, VkSemaphore render_finished,
		bool frame_has_new_content, u32 real_index, VkImage real_image, u32 slot_index, bool overlay_ok,
		size_t wanted, VkExtent2D guest_extent, bool captured, VkExtent2D capture_extent,
		std::array<float, 4> draw_rect, bool draw_linear, bool posted, const DeferredGsSubmit& deferred)
	{
		// Step 3r: every decline below presents the real frame itself;
		// when the GS submission was deferred to this job, the GS
		// buffers must be submitted first (alone, signalling
		// render-finished for that present), or the frame would never
		// be submitted at all. slot_fence is the slot's fence when it
		// was already reset for this job, VK_NULL_HANDLE before that.
		const auto decline_present = [&](VkFence slot_fence) {
			SubmitDeferredGsAlone(deferred, render_finished, slot_fence);
			PresentRealFrameOnDecline(present_queue, swap_chain, render_finished, real_index);
		};
		// The capture flag was consumed by the wrapper, on the GS thread
		// at post time, and arrives as `captured` — consumed on every
		// posted or inline call, generating or not, so a copy from a
		// declined frame is never read as a later frame's. It used to be
		// exchanged here, at job start (step 2), when a frame-start wait
		// guaranteed the next CaptureGameFrame could not have run yet.
		// Since step 3f there is no such wait, and CaptureGameFrame
		// rewrites the flag — and the capture extent, draw rectangle and
		// filter with it — while a lapped job is still starting, so the
		// consume and the snapshots of all four moved to the post, with
		// the rest (see PresentWithGeneration).

		// Step 3b: this decline stays the caller's. Frame generation is not
		// running (or there is no swap chain to present into), so there is
		// nothing here to present with; the caller's ordinary path owns the
		// frame, including the acquire-cache reset this return precedes.
		if (!s_active || !swap_chain || !s_frame_gen)
		{
			// Step 3r: a deferred frame cannot be handed back — the GS
			// thread already skipped its submit — so submit and
			// present it here like every other decline.
			if (deferred.command_buffer_count > 0)
			{
				decline_present(VK_NULL_HANDLE);
				return true;
			}
			return false;
		}

		// Step 3c: the swap chain's acquire cache is NOT cleared here any
		// more. Step 2 moved the clear to this entry (from step 5 below);
		// step 3c moved it once more, into the wrapper on the GS thread,
		// before the post. The caller's pre-acquire of the next image
		// follows the post immediately, and a posted job may only start
		// after it has run — a clear at job entry could then land on the
		// fresh result and lose the image, or the pre-acquire could beat
		// the clear and hand back this frame's cached one. The wrapper's
		// position fixes the order: clear first, pre-acquire after. See
		// PresentWithGeneration. (Step 3s removed that pre-acquire;
		// the next acquire is DoBeginPresent's, behind the gate.)

		// Nothing new to interpolate between. Pause menus, boot screens before the GS has any
		// output, and the blank frames a fade produces all land here — inventing motion across
		// them is wrong AND costs a full generation pass per frame to do it.
		if (!frame_has_new_content)
		{
			s_frame_index = 0;
			s_diag_no_content++;
			DrainPresenter();
			NoteFramesDisplayed(1, 0);
			decline_present(VK_NULL_HANDLE);
			return true;
		}
		s_diag_frames++;

		// A resize between Initialize and here would have us reading mismatched extents. Decline
		// the frame; the caller presents normally and the next Initialize picks up the new size.
		// Step 3b: this decline stays the caller's too. It is the one decline whose present
		// result the caller acts on (an OUT_OF_DATE, or a SUBOPTIMAL after a surface rotation,
		// feeds its resize request), and it happens exactly on the geometry-change frame —
		// handing it to the presenter queue would drop that result.
		// Step 3c: the wrapper checks the geometry before posting and returns false itself, so
		// on the posted path this is a backstop for a change that cannot actually intervene —
		// geometry only changes on the GS thread, which posts only after the check and drains
		// jobs before rebuilding. A posted job cannot hand the frame back (the caller was
		// already told it was taken), so if it ever did fire, it presents the real frame itself
		// like every other decline and drops the resize hint for one frame. The inline path
		// (posted == false) keeps the caller's ownership, and with it the result handling.
		if (swap_chain->GetImageWidth() != s_extent.width || swap_chain->GetImageHeight() != s_extent.height)
		{
			s_diag_other++;
			DrainPresenter();
			NoteFramesDisplayed(1, 0);
			if (posted || deferred.command_buffer_count > 0)
			{
				decline_present(VK_NULL_HANDLE);
				return true;
			}
			return false;
		}

		// Step 2: real_index / real_image arrive snapshotted from the GS
		// thread at post time (see PresentWithGeneration below). The worker
		// must not read them back from the swap chain: once posting stops
		// waiting, the GS thread's next acquire may already have moved
		// m_current_image on by the time this job runs.
		if (s_gen_images.empty())
		{
			s_diag_other++;
			DrainPresenter();
			NoteFramesDisplayed(1, 0);
			decline_present(VK_NULL_HANDLE);
			return true;
		}

		// 1. Record the chain work for this frame, then ask how many frames to interpolate.
		//    WantedGenerations drives the PACER, which is the whole reason a game bouncing
		//    between 60 and 30fps does not judder here: the count varies to hold the presented
		//    rate steady rather than blindly multiplying whatever arrived.
		// ★ Take this frame's slot and WAIT for the GPU to be done with it before touching
		// anything in it. Without this, the reset below hits a command buffer that may still be
		// executing and the submit below resubmits one that is still pending — both undefined,
		// and both were reliably fatal on the first frame that recorded a real dispatch chain.
		// Step 3a: slot_index arrives from the GS thread at post time (see
		// PresentWithGeneration below), which is the same arithmetic the impl used to do
		// itself — the GS thread is the only poster and it waits for each job, so the
		// value cannot have moved. The slot's overlay was already prepared there too.
		FrameSlot& slot = s_slots[slot_index];
		if (slot.submitted)
		{
			// Bounded rather than UINT64_MAX: a lost surface must not wedge the GS thread. If it
			// does expire, generation is declined and the real frame goes out on its own
			// (PresentRealFrameOnDecline).
			static constexpr u64 kSlotTimeoutNs = 200ull * 1000 * 1000;
			const u64 slotwait_start = DiagNowNs();
			const VkResult slot_wait = vkWaitForFences(s_vk_device, 1, &slot.fence, VK_TRUE, kSlotTimeoutNs);
			const u64 slotwait_ns = DiagNowNs() - slotwait_start;
			s_diag_slotwait_ns += slotwait_ns;
			DiagNoteBlockEvent(9, slotwait_ns, slotwait_start + slotwait_ns);
			if (slot_wait != VK_SUCCESS)
			{
				s_diag_other++;
				DrainPresenter();
				NoteFramesDisplayed(1, 0);
				decline_present(VK_NULL_HANDLE);
				return true;
			}
		}
		// Step 3o: the Process recording segment starts once the slot
		// is ours (slot wait excluded; it has its own total).
		const u64 jproc_start = DiagNowNs();
		vkResetFences(s_vk_device, 1, &slot.fence);
		if (slot.timed)
		{
			u64 ticks[2] = {};
			if (vkGetQueryPoolResults(s_vk_device, s_query_pool, slot_index * 2, 2, sizeof(ticks), ticks,
					sizeof(u64), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
			{
				s_gpu_ns_sum += static_cast<double>((ticks[1] - ticks[0]) & s_tick_mask) * s_ns_per_tick;
				s_gpu_samples++;
			}
			slot.timed = false;
		}

		// Step 3a: PrepareOverlay no longer runs here — the GS thread already read the ImGui
		// draw data into this slot's overlay_draws before posting (see PresentWithGeneration).
		// overlay_ok is false when there was nothing to prepare for, or when preparing was
		// skipped, and then generation works on the finished screen as before.
		const bool game_res = captured && overlay_ok;

		const VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
			VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
		vkResetCommandBuffer(slot.cmd, 0);
		if (vkBeginCommandBuffer(slot.cmd, &begin) != VK_SUCCESS)
		{
			decline_present(slot.fence);
			return true;
		}
		if (s_query_pool != VK_NULL_HANDLE)
		{
			vkCmdResetQueryPool(slot.cmd, s_query_pool, slot_index * 2, 2);
			vkCmdWriteTimestamp(slot.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s_query_pool, slot_index * 2);
		}

		const Vulkan::vk::CommandBuffer cmdbuf{slot.cmd};
		if (game_res)
		{
			// The render-finished wait covers only colour-attachment output; this barrier extends it
			// to the copy frame generation begins with and makes the captured frame visible to it.
			TransitionImage(slot.cmd, *s_capture.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
				VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
			s_frame_gen->Process(*s_device, cmdbuf, *s_capture.image, s_gen_images[0].view, capture_extent,
				s_format, capture_extent);
			s_last_run_extent = capture_extent;
		}
		else
		{
			// The ported passes expect a presentable image in GENERAL; PCSX2 hands it over in
			// PRESENT_SRC_KHR and needs it back that way.
			TransitionImage(slot.cmd, real_image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_GENERAL,
				VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT);

			// Process only null-checks the view (Eden uses it as a capability probe) — the presented
			// frame is COPIED into the chain, never written through a view. Hand it one of ours.
			//
			// The last argument must be the size the game was drawn at, not the screen's: the automatic
			// flow scale compares it with the screen so the optical flow runs at about the detail the
			// frame has. The frame just presented is the GS device's current.
			// Step 3c: guest_extent arrives snapshotted from the GS thread (see
			// PresentWithGeneration). The worker must not read the GS device's current
			// texture here: by the time this runs, the GS thread is drawing the next frame,
			// whose current texture is a different one.
			s_frame_gen->Process(*s_device, cmdbuf, real_image, s_gen_images[0].view, s_extent, s_format,
				guest_extent);
			s_last_run_extent = s_extent;
		}
		s_last_run_game = game_res;
		s_fp16_active.store(s_frame_gen->UsingFp16(), std::memory_order_relaxed);

		// Frame generation turned itself off: its shaders could not be loaded or built. Say why, once,
		// on the overlay and in the log, and let the settings screen report it as a failure.
		if (s_frame_gen->IsUnavailable() && !s_no_shaders.load(std::memory_order_relaxed))
		{
			const char* why = s_frame_gen->UnavailableReason();
			Console.Error("LSFG: frame generation turned off: %s.", why);
			{
				std::unique_lock lock(s_failure_mutex);
				s_failure_reason = why;
			}
			s_no_shaders.store(true, std::memory_order_relaxed);
			s_init_failed.store(true, std::memory_order_relaxed);
		}

		// Step 3w (layer split), N-layer slice 2: the generated
		// frames' destination chains. With the split adopted
		// (Initialize validated multiplier - 1 chains, geometry,
		// format and a spare image each) generated frame i's
		// acquire, copy, overlay and present go through chain i, so
		// every drawable pool carries one frame per real frame
		// instead of the main pool carrying multiplier frames with
		// zero slack. The geometry is re-checked here because a
		// resize recovery can rebuild the main chain between
		// Initialize and this job; any mismatch falls back to the
		// main chain for every generated frame this job rather than
		// copying into the wrong extent. Real-frame paths keep
		// swap_chain.
		const bool split = SplitAdopted();
		const auto dst_chain_for = [split, swap_chain](size_t i) -> VKSwapChain* {
			return split ? AdoptedGenChain(i) : swap_chain;
		};

		// ★ The budget is what Vulkan allows us to HOLD, not the image count. Using
		// GetImageCount() - 1 here is what crashed the driver: with min=3 and 3 images the real
		// budget is zero, and acquiring anyway is undefined behaviour rather than a failed call.
		// Under the split each generated chain's budget covers its
		// one generated frame; the loop below checks it per chain.
		const size_t acquire_budget = swap_chain->GetExtraAcquirableImages();
		const size_t per_frame_images = std::max<u32>(s_multiplier, 2u) - 1u;
		static constexpr u64 kGeneratedAcquireTimeoutNs = 50ull * 1000 * 1000;
		// Step 3c: `wanted` arrives from the GS thread, which asked the pacer
		// at post time (see PresentWithGeneration). Plan() reads the interval
		// between its calls as its input; on the worker it measured job jitter
		// instead of frame cadence, and one >100ms misread parked generation
		// in Stabilize for a second, which delayed the next job, which
		// misread again — the build #29 collapse. The capacity it was given
		// is the same expression used here before (the extra-acquirable
		// count is fixed when the chain is built); acquire_budget below is
		// still read live, for the acquire loop's own bound.
		const size_t available = s_frame_gen->GeneratedFrameCount();
		const size_t generations = std::min(wanted, available);
		if (generations == 0)
		{
			if (wanted == 0)
				s_diag_pacer_zero++;
			else
				s_diag_no_available++;
		}

		// 2. Acquire a swap chain image per generated frame and record its generation pass. The
		//    acquires happen BEFORE the single submit below because that submit has to wait on
		//    every acquire semaphore at once.
		u32 acquired_index[VideoCore::FrameGen::MAX_GENERATIONS] = {};
		size_t acquired = 0;
		const u64 genloop_start = DiagNowNs();
		s_diag_cyc_jproc_ns += genloop_start - jproc_start;
		for (size_t i = 0; i < generations && i < VideoCore::FrameGen::MAX_GENERATIONS &&
			(split || i < acquire_budget);
			i++)
		{
			VKSwapChain* const dst_chain = dst_chain_for(i);
			if (split && dst_chain->GetExtraAcquirableImages() < 1)
				break; // no spare image on this layer's pool; drop the rest
			// ★ Bounded, but NOT zero. A zero timeout looks right — an interpolated frame is a
			// bonus, so why stall for one — and it silently disables the entire feature: under
			// FIFO the presentation engine hands an image back at a vblank, so at steady state
			// nothing is EVER free instantly, every acquire returns VK_NOT_READY, and every
			// generated frame is dropped. Observed exactly that on an Adreno 740. Waiting for a
			// display slot IS the mechanism: presenting two frames per rendered frame means
			// waiting for the second slot.
			u32 image_index = 0;
			VkResult acq;
			const u64 gacq_start = DiagNowNs();
			{
				// Step 3c: the GS thread acquires the next real image at the
				// end of the same present (the caller's pre-acquire), at the
				// same time as this can run; vkAcquireNextImageKHR needs the
				// swap chain externally synchronised, so both sides take
				// AcquireMutex() around the call. Only the call is locked —
				// the fence wait below stays outside it. Step 3s moved the
				// GS acquire behind the gate in DoBeginPresent, so in the
				// steady state it no longer overlaps this job at all; the
				// mutex stays for the paths that still can (resize
				// recovery, blank frames).
				std::lock_guard lock(dst_chain->AcquireMutex());
				acq = vkAcquireNextImageKHR(s_vk_device, dst_chain->GetSwapChain(),
					kGeneratedAcquireTimeoutNs, VK_NULL_HANDLE, slot.acquire_fences[i], &image_index);
			}
			// Step 3e: how long the job stalls at each generation acquire
			// (AcquireMutex contention plus the call itself), split out of
			// the genloop total it used to hide inside. The fence wait after
			// a successful acquire stays in genloop, untimed separately.
			const u64 gacq_ns = DiagNowNs() - gacq_start;
			s_diag_gacq_ns += gacq_ns;
			if (gacq_ns > s_diag_gacq_max_ns)
				s_diag_gacq_max_ns = gacq_ns;
			DiagNoteBlockEvent(6, gacq_ns, gacq_start + gacq_ns);
			if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR)
			{
				if (acquired == 0)
					s_diag_last_acquire = static_cast<int>(acq);
				break; // nothing free, out of date, or lost — still present the real frame
			}
			if (image_index >= dst_chain->GetImageCount())
				break;

			// Block until the image is genuinely ours before recording anything that touches it.
			// This is what the semaphore wait in the submit used to do.
			// Step 3k: timed separately for the blocks line; until now it
			// hid inside the genloop total.
			const u64 genfence_start = DiagNowNs();
			const VkResult genfence_wait = vkWaitForFences(s_vk_device, 1, &slot.acquire_fences[i], VK_TRUE,
				kGeneratedAcquireTimeoutNs);
			const u64 genfence_ns = DiagNowNs() - genfence_start;
			DiagNoteBlockEvent(10, genfence_ns, genfence_start + genfence_ns);
			// Step 3o: split out of the genloop total, like gacq.
			s_diag_cyc_genfence_ns += genfence_ns;
			if (genfence_ns > s_diag_cyc_genfence_max_ns)
				s_diag_cyc_genfence_max_ns = genfence_ns;
			if (genfence_wait != VK_SUCCESS)
				break;
			vkResetFences(s_vk_device, 1, &slot.acquire_fences[i]);

			GenImage& gen = s_gen_images[(s_frame_index % s_slots.size()) * per_frame_images + i];
			// Generate into OUR image, not the swap chain's — see the note on s_gen_images.
			s_frame_gen->GenerateInto(*s_device, cmdbuf, *gen.image, gen.view, i);
			// The pass leaves our image in GENERAL. Copy it into the acquired swap chain image,
			// then hand that back to the presentation engine.
			VkImage dst = dst_chain->GetImage(image_index);
			TransitionImage(slot.cmd, *gen.image, VK_IMAGE_LAYOUT_GENERAL,
				VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
			TransitionImage(slot.cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);

			if (game_res)
			{
				// Generated at the game's size: blit it into the rectangle the real frame went to, on
				// black where the frame doesn't reach (the acquired image holds whatever it last showed).
				const auto edge = [](float v, u32 limit) {
					return static_cast<s32>(std::clamp<long>(std::lround(v), 0, static_cast<long>(limit)));
				};
				const s32 x0 = edge(draw_rect[0], s_extent.width), y0 = edge(draw_rect[1], s_extent.height);
				const s32 x1 = edge(draw_rect[2], s_extent.width), y1 = edge(draw_rect[3], s_extent.height);
				if (x0 > 0 || y0 > 0 || x1 < static_cast<s32>(s_extent.width) || y1 < static_cast<s32>(s_extent.height))
				{
					const VkClearColorValue black = {};
					const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
					vkCmdClearColorImage(slot.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
					TransitionImage(slot.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
						VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
				}
				if (x1 > x0 && y1 > y0)
				{
					VkImageBlit blit = {};
					blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
					blit.srcOffsets[1] = {static_cast<s32>(capture_extent.width), static_cast<s32>(capture_extent.height), 1};
					blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
					blit.dstOffsets[0] = {x0, y0, 0};
					blit.dstOffsets[1] = {x1, y1, 1};
					vkCmdBlitImage(slot.cmd, *gen.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst,
						VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, draw_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
				}
			}
			else
			{
				VkImageCopy region = {};
				region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
				region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
				region.extent = {s_extent.width, s_extent.height, 1};
				vkCmdCopyImage(slot.cmd, *gen.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst,
					VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
			}

			const VkFramebuffer overlay_fb = (game_res && !slot.overlay_draws.empty()) ?
												 dst_chain->GetTexture(image_index)->GetFramebuffer(false) :
												 VK_NULL_HANDLE;
			if (overlay_fb != VK_NULL_HANDLE)
			{
				TransitionImage(slot.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
					VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
					VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
				DrawOverlay(slot.cmd, overlay_fb, slot);
				TransitionImage(slot.cmd, dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
					VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT);
			}
			else
			{
				TransitionImage(slot.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
					VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT);
			}

			acquired_index[acquired++] = image_index;
		}
		const u64 genloop_end = DiagNowNs();
		s_diag_genloop_ns += genloop_end - genloop_start;

		// Only the finished-screen path borrowed the real image.
		if (!game_res)
		{
			TransitionImage(slot.cmd, real_image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
				VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT);
		}

		if (s_query_pool != VK_NULL_HANDLE)
			vkCmdWriteTimestamp(slot.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_query_pool, slot_index * 2 + 1);
		if (vkEndCommandBuffer(slot.cmd) != VK_SUCCESS)
		{
			DrainPresenter();
			decline_present(slot.fence);
			return true;
		}
		// Step 3o: genloop end to command-buffer end (the real-image
		// transition back, the closing timestamp, vkEndCommandBuffer).
		s_diag_cyc_jend_ns += DiagNowNs() - genloop_end;

		if (!EnsurePresenter(present_queue))
		{
			DrainPresenter();
			decline_present(slot.fence);
			return true;
		}

		// 3. ONE submit. It waits on the caller's render-finished semaphore plus every acquire,
		//    and signals one semaphore per present that follows — see the note by s_cmd_pool for
		//    why this is not a submit per frame.
		VkSemaphore wait_sems[1 + VideoCore::FrameGen::MAX_GENERATIONS] = {};
		VkPipelineStageFlags wait_stages[1 + VideoCore::FrameGen::MAX_GENERATIONS] = {};
		u32 wait_count = 0;
		// Step 3r: on the merged path the wait is the swap chain's
		// image-available semaphore (what the GS submit waited on) and
		// render-finished is neither waited nor signalled — the slot
		// buffer executes after the GS buffers in the same batch,
		// ordered by its existing ALL_COMMANDS barriers (capture /
		// real-image transitions), which synchronise in queue
		// submission order across command buffers. On the ordinary
		// path the wait is render-finished, as before.
		const bool merged = deferred.command_buffer_count > 0;
		wait_sems[wait_count] = merged ? deferred.image_available : render_finished;
		wait_stages[wait_count++] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;

		VkCommandBuffer submit_cbs[3] = {};
		u32 submit_cb_count = 0;
		if (merged)
		{
			for (u32 i = 0; i < deferred.command_buffer_count; i++)
				submit_cbs[submit_cb_count++] = deferred.command_buffers[i];
		}
		submit_cbs[submit_cb_count++] = slot.cmd;

		const u32 signal_count = static_cast<u32>(acquired) + 1u;
		VkSubmitInfo submit = {};
		submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submit.waitSemaphoreCount = wait_count;
		submit.pWaitSemaphores = wait_sems;
		submit.pWaitDstStageMask = wait_stages;
		submit.commandBufferCount = submit_cb_count;
		submit.pCommandBuffers = submit_cbs;
		submit.signalSemaphoreCount = signal_count;
		submit.pSignalSemaphores = slot.done_sems.data();

		// The fence is what lets this slot be reused safely N frames from now.
		// Step 3a: the graphics queue needs external synchronisation, so this submit is
		// serialised against the GS thread's submit in GSDeviceVK::SubmitCommandBuffer
		// with the shared mutex (see GetGraphicsQueueSubmitMutex). On the present
		// path the step 3l/3m pre-submit gate (restored by step 3o) has already
		// waited for this job before the GS submit, so the lock contends only
		// against the GS thread's non-present submits.
		VkResult submit_res;
		u64 w_lock_ns = 0;
		u64 w_call_ns = 0;
		u64 w_call_start = 0;
		u64 w_call_end = 0;
		{
			// Step 3k: split lock wait from the call itself, mirroring
			// DiagNoteGsSubmit on the GS thread. jobmax bounds their
			// sum already; the split says whether the worker ever holds
			// the mutex long enough to be the GS thread's block, and
			// whether its own call blocks the way the GS thread's does.
			const u64 w_lock_start = DiagNowNs();
			std::unique_lock lock(s_graphics_queue_submit_mutex);
			w_call_start = DiagNowNs();
			// Step 3r: the merged submit carries the GS frame resource's
			// fence; the slot fence follows on a trailing empty submit
			// under the same lock, queue order putting its signal after
			// the merged work. The empty submit touches no swap chain
			// image, so it pays no drawable wait. w call covers both.
			submit_res = vkQueueSubmit(GSDeviceVK::GetInstance()->GetGraphicsQueue(), 1, &submit,
				merged ? deferred.fence : slot.fence);
			if (merged && submit_res == VK_SUCCESS)
			{
				VkSubmitInfo empty = {};
				empty.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
				if (vkQueueSubmit(GSDeviceVK::GetInstance()->GetGraphicsQueue(), 1, &empty, slot.fence) !=
					VK_SUCCESS)
				{
					Console.Error("LSFG: empty submit failed; frame generation turned off.");
					s_init_failed.store(true, std::memory_order_relaxed);
				}
				s_diag_cyc_deferred_n.fetch_add(1, std::memory_order_relaxed);
			}
			w_call_end = DiagNowNs();
			w_lock_ns = w_call_start - w_lock_start;
			w_call_ns = w_call_end - w_call_start;
		}
		// Step 3k Fix1: diag folded in after the submit mutex is
		// released (mirroring DiagNoteGsSubmit on the GS thread), so
		// the blocks mutex is never nested inside the submit mutex and
		// the GS thread's lock wait is not extended by bookkeeping.
		s_diag_w_lock_ns.fetch_add(w_lock_ns, std::memory_order_relaxed);
		DiagUpdateMax(s_diag_w_lock_max_ns, w_lock_ns);
		s_diag_w_call_ns.fetch_add(w_call_ns, std::memory_order_relaxed);
		DiagUpdateMax(s_diag_w_call_max_ns, w_call_ns);
		s_diag_w_submit_n.fetch_add(1, std::memory_order_relaxed);
		if (w_call_ns > 50ull * 1000 * 1000)
			s_diag_w_call_big.fetch_add(1, std::memory_order_relaxed);
		DiagNoteBlockEvent(3, w_lock_ns, w_call_start);
		DiagNoteBlockEvent(2, w_call_ns, w_call_end);
		if (submit_res != VK_SUCCESS)
		{
			DrainPresenter();
			// Step 3r: a failed merged submit never signalled
			// render-finished; signal it (and both fences) empty so
			// the decline present cannot hang. No-op when not merged.
			SignalDeferredDecline(deferred, render_finished, slot.fence);
			PresentRealFrameOnDecline(present_queue, swap_chain, render_finished, real_index);
			return true;
		}
		slot.submitted = true;
		slot.timed = s_query_pool != VK_NULL_HANDLE;

		s_frame_index++;

		// 4. Hand the presents to the presenter thread: generated frames first
		//    (they sit between the previous real frame and this one), then the
		//    real frame. The presenter issues them in this order on the present
		//    queue, which is what puts them on screen in that order. Counting
		//    happens here, at issue time; a failed present is logged by the
		//    presenter and the frame simply shows longer.
		if (!s_pace_gate_logged)
		{
			s_pace_gate_logged = true;
			const bool timing_ext = GSDeviceVK::GetInstance()->GetOptionalExtensions().vk_google_display_timing;
			Console.WriteLn("LSFG pacing gate: VK_GOOGLE_display_timing %s, refresh fn %s, past-timing fn %s.",
				timing_ext ? "enabled" : "NOT enabled", vkGetRefreshCycleDurationGOOGLE ? "present" : "MISSING",
				vkGetPastPresentationTimingGOOGLE ? "present" : "MISSING");
		}

		u32 presented_generated = 0;
		for (size_t i = 0; i < acquired; i++)
		{
			VKSwapChain* const dst_chain = dst_chain_for(i);
			const int gen_layer_index = split ? static_cast<int>(i) : -1;
			if (!EnqueuePresent({dst_chain->GetSwapChain(), slot.done_sems[i], acquired_index[i],
					gen_layer_index}))
			{
				// The presenter is stopping (shutdown on this same thread makes
				// this unreachable in practice): present directly, waiting on
				// the same semaphore the job would have, so the signal is still
				// consumed exactly once.
				const VkPresentInfoKHR present = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 1,
					&slot.done_sems[i], 1, dst_chain->GetSwapChainPtr(), &acquired_index[i], nullptr};
				// SUBOPTIMAL still presents (and consumes the wait
				// semaphore), exactly as the presenter path treats
				// it; breaking here would leave the remaining
				// done-semaphores signalled and unconsumed.
				const VkResult present_res = vkQueuePresentKHR(present_queue, &present);
				if (present_res != VK_SUCCESS && present_res != VK_SUBOPTIMAL_KHR)
					Console.Warning("LSFG: direct present failed (%d); frame dropped.",
						static_cast<int>(present_res));
				// Step 3z: direct-present fallback stamps the toggle
				// exactly like the presenter path does.
				if (gen_layer_index >= 0)
					NoteGenPresented(static_cast<unsigned>(gen_layer_index));
			}
			// N-layer slice 2 measurement for the [LSFG nlayer] dev line.
			if (gen_layer_index >= 0)
				s_diag_gen_presented[static_cast<size_t>(gen_layer_index)]++;
			presented_generated++;
		}

		if (generations > 0 && acquired == 0)
			s_diag_acquire_fail++;
		s_diag_presented += presented_generated;

		// 5. The real frame goes out last, after whatever generated frames made it.
		// (The acquire cache is cleared in the wrapper, before the post; see above.)
		if (!EnqueuePresent({swap_chain->GetSwapChain(), slot.done_sems[acquired], real_index}))
		{
			const VkPresentInfoKHR present = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 1,
				&slot.done_sems[acquired], 1, swap_chain->GetSwapChainPtr(), &real_index, nullptr};
			vkQueuePresentKHR(present_queue, &present);
		}
		// Step 3o: submit end to here (present enqueue; the pacing-gate
		// log line above is one-time). Stamped before
		// NoteFramesDisplayed so the 10 s diag printing it occasionally
		// does is not charged to the job.
		s_diag_cyc_jenq_ns += DiagNowNs() - w_call_end;
		NoteFramesDisplayed(1, presented_generated);
		return true;
	}

	bool PresentWithGeneration(
		VkQueue present_queue, VKSwapChain* swap_chain, VkSemaphore render_finished, bool frame_has_new_content)
	{
		// Step 3c: the post is asynchronous from here on. This returns as
		// soon as the frame has been handed to the step worker, and the
		// generation overlaps the GS thread's work on the next frame (its
		// recording, and the caller's pre-acquire at the end of this
		// present). The depth is exactly one job: wait here, before
		// touching anything the previous job reads, until it has finished.
		// Every snapshot below — the swap chain image, the slot and its
		// overlay, the guest extent, the pacer's answer — is taken after
		// this gate, on the GS thread, for the reason steps 2 and 3a took
		// theirs here: once a job is posted, the worker owns the state
		// until the next gate. (Steps 1-3b posted the same job and then
		// waited for it; the wait is the only thing that moved.)
		// Step 3f: through step 3e, UpdateFrameGeneration also waited
		// at the top of every DoBeginPresent — and because the post is
		// the last act of a present, the job had almost no runway
		// before that wait, so it cost the job's full length (step 3e
		// measured it as the missing ~4-8.4ms of the 25ms frame).
		// Step 3l: this gate alone never bounded drawable in-flight —
		// it sits after the GS submit — so a second gate was added
		// immediately before that submit
		// (WaitForPendingJobBeforeSubmit). Step 3m showed the
		// presenter-queue drain there is what breaks the drawable
		// cycle; step 3n removed the job wait from that gate and
		// crashed in MoltenVK's drawable handling, so step 3o
		// restored it. In the steady state the pre-submit gate has
		// therefore already waited for the previous job by the time
		// this gate runs, and this wait is ~0; it stays as the
		// guarantee for the snapshots below on every path that
		// reaches the post, and it is what keeps the depth at
		// exactly one job.
		WaitForStepJobComplete();

		// The declines that stay synchronous. A posted job's result is
		// invisible to the caller, so anything that must return false has
		// to be decided here, before the post. Frame generation is not
		// running (or there is no swap chain to present into): the
		// caller's ordinary path owns the frame, including the
		// acquire-cache reset, which its path performs itself. (The impl
		// repeats the check as a backstop for its inline path.)
		if (!s_active || !swap_chain || !s_frame_gen)
			return false;

		// Step 3c: the swap chain's acquire cache is cleared here, on the
		// GS thread, instead of at job entry (where step 2 put it), so
		// the next acquire cannot hand back this frame's cached image
		// and its un-rotated semaphore slot. Step 3s removed the
		// caller's pre-acquire that used to follow this return: the
		// next frame now acquires in DoBeginPresent after the gate,
		// and the job's own acquires are serialised against it by
		// VKSwapChain::AcquireMutex() (and, since the gate waits for
		// the job first, do not overlap it at all in the steady
		// state).
		swap_chain->ResetImageAcquireResult();

		// The resize-transient frame stays the caller's as well (step
		// 3b): its present result feeds the caller's resize request, which
		// a posted job could never report back. Checking here loses
		// nothing — the geometry only changes on this thread, and every
		// change point drains the job first (UpdateFrameGeneration's
		// conditional waits and DoBeginPresent's resize recovery since
		// step 3f; the frame-start blanket wait before that) — and
		// the impl keeps a self-present backstop for the posted case
		// regardless. The bookkeeping matches what the impl did on this
		// path, and it runs after the gate, so the counters it touches
		// are not racing the previous job.
		if (swap_chain->GetImageWidth() != s_extent.width || swap_chain->GetImageHeight() != s_extent.height)
		{
			s_diag_other++;
			DrainPresenter();
			NoteFramesDisplayed(1, 0);
			return false;
		}

		// Step 2: snapshot the frame's swap chain image here, on the GS
		// thread, before posting. The GS thread has submitted this frame
		// into the current image and has not acquired the next one yet, so
		// this is the frame's image by construction; the worker must not
		// re-read it later (see PresentWithGenerationImpl). The values are
		// identical to what the impl used to read.
		const u32 real_index = swap_chain->GetCurrentImageIndex();
		const VkImage real_image = swap_chain->GetImage(real_index);
		// Step 3f: the capture state joins the snapshots. The impl used
		// to consume s_captured itself, at job start, and read the
		// capture extent, draw rectangle and filter live — safe while a
		// frame-start wait guaranteed the next CaptureGameFrame had not
		// run yet. With that wait gone, CaptureGameFrame (in the next
		// frame's EndPresent, before its submit) rewrites all four while
		// a lapped job may still be starting, so the consume and the
		// values move here, to the same side of the gate as everything
		// else the job needs. The consume keeps its exact reach: frames
		// the two declines above turned away never consumed the flag
		// (the impl never ran), and frames that reach this point always
		// did. What the snapshot cannot cover is the capture image's
		// contents — see CaptureGameFrame for the bounded consequence.
		const bool captured = std::exchange(s_captured, false);
		const VkExtent2D capture_extent = s_capture_extent;
		const std::array<float, 4> draw_rect = {s_draw_rect[0], s_draw_rect[1], s_draw_rect[2], s_draw_rect[3]};
		const bool draw_linear = s_draw_linear;
		// Step 3a: read the ImGui overlay on the GS thread, before posting, into this
		// frame's slot (see PrepareOverlay). The worker must not read ImGui draw data:
		// once posting stops waiting, the GS thread draws the next frame's overlay while
		// the worker is still running. This runs on the thread the overlay was drawn
		// on, at the moment the worker used to run it.
		// The slot is this frame's by the same arithmetic the impl used (s_frame_index
		// only moves inside the impl, after a successful submit — and the gate above
		// has just waited for the previous job, so the value is settled). PrepareOverlay writes the slot's overlay buffers, which
		// ReserveOverlayBuffer only allows once the slot's fence has signalled, so wait
		// for it here first — the same 200ms bound as the slot wait in the impl. If it
		// has not signalled, leave the buffers alone and take the finished-screen path
		// for this frame (overlay_ok false), exactly as a failed PrepareOverlay did.
		// The `captured` snapshot above mirrors the old short-circuit
		// (captured && PrepareOverlay): with no captured game frame there
		// is no overlay to prepare.
		u32 slot_index = 0;
		bool overlay_ok = true;
		if (s_active && !s_slots.empty())
		{
			slot_index = static_cast<u32>(s_frame_index % s_slots.size());
			FrameSlot& slot = s_slots[slot_index];
			if (captured)
			{
				const bool fence_done = !slot.submitted ||
					vkWaitForFences(s_vk_device, 1, &slot.fence, VK_TRUE, 200ull * 1000 * 1000) == VK_SUCCESS;
				overlay_ok = fence_done && PrepareOverlay(slot);
			}
		}
		// Step 3c: the guest extent the finished-screen path feeds the
		// chain, snapshotted here like the rest. The worker must not read
		// the GS device's current texture: by the time the job runs, the
		// GS thread is drawing the next frame, whose current texture is a
		// different one. The value is the one the impl used to read — this
		// frame's rendering is what is current at post time.
		VkExtent2D guest_extent = s_extent;
		if (const GSTexture* const current = g_gs_device->GetCurrent())
			guest_extent = {static_cast<u32>(current->GetWidth()), static_cast<u32>(current->GetHeight())};

		// Step 3c: ask the pacer here, on the GS thread. Plan() reads the
		// interval between its calls as its input, so it has to be called
		// at present cadence; on the worker it measured job jitter instead
		// (one >100ms misread parks generation in Stabilize for a second,
		// which delays the next job, which misreads again — build #29's
		// collapse, and the reason the old decoupled patch moved this
		// same call to its enqueue). It is fed on exactly the frames that
		// would have reached the call inside the impl: new content, and
		// generation images ready. The two declines above return before
		// this; the job-internal ones (slot wait, begin failure) can
		// still decline after the pacer has been fed — one extra sample
		// on rare failure frames, where the impl used not to feed it.
		// The capacity is the same expression the impl used; the
		// extra-acquirable count is fixed when the chain is built. One
		// consequence to be aware of: Process() inside the job now reads
		// the plan this call just made, where it used to read the
		// previous frame's — the plan a frame is generated under is one
		// frame fresher, nothing more.
		// Step 3i: the same call, unfolded so the pacer's decision record
		// can be folded into the window counters before the post. The
		// condition, the capacity expression and the value are unchanged;
		// frames the condition turns away still never feed the pacer.
		size_t wanted = 0;
		if (frame_has_new_content && !s_gen_images.empty())
		{
			// Step 3w: capacity is the destination pools' spare-image
			// count. N-layer slice 2: under the split each generated
			// chain spares one image for its one generated frame, so
			// capacity is multiplier - 1; on the single chain it is
			// the main chain's spare count, as before. The adopted
			// chains are only set when Initialize validated them, and
			// the gate above means they cannot change under this read.
			const size_t capacity = SplitAdopted() ?
				s_multiplier - 1u :
				std::min<size_t>(s_multiplier - 1u, swap_chain->GetExtraAcquirableImages());
			wanted = s_frame_gen->WantedGenerations(capacity);
			NotePacerDiag(s_frame_gen->LastPacerDiag());
		}

		// Step 3r: consume the deferred GS submission stashed by
		// SubmitCommandBuffer, if any. This is past every wrapper
		// decline, so from here the job (or the inline run) owns the
		// submission and presents the frame exactly once; a stash left
		// by an earlier decline stays for the GS thread's fallback.
		DeferredGsSubmit deferred;
		TakePendingDeferredGsSubmit(&deferred);

		if (!EnsureStepWorker())
		{
			// The worker could not start: run in line, synchronously, and
			// keep the synchronous contract — the impl's result IS the
			// answer here, including a false from its resize backstop.
			return PresentWithGenerationImpl(present_queue, swap_chain, render_finished, frame_has_new_content,
				real_index, real_image, slot_index, overlay_ok, wanted, guest_extent, captured, capture_extent,
				draw_rect, draw_linear, false, deferred);
		}
		{
			std::lock_guard lock(s_step_mutex);
			s_step_done = false;
			s_step_posted_ns = DiagNowNs();
			// Step 3o: the runway stamp the next frame's pre-submit
			// gate consumes (post to gate entry = overlapped GS
			// production). Same instant as the job's own post stamp.
			s_diag_cyc_post_ns.store(s_step_posted_ns, std::memory_order_relaxed);
		if (deferred.command_buffer_count > 0)
			s_deferred_job_outstanding.store(true, std::memory_order_release);
			s_step_task = [present_queue, swap_chain, render_finished, frame_has_new_content, real_index,
				real_image, slot_index, overlay_ok, wanted, guest_extent, captured, capture_extent, draw_rect,
				draw_linear, deferred] {
				const bool result = PresentWithGenerationImpl(present_queue, swap_chain, render_finished,
					frame_has_new_content, real_index, real_image, slot_index, overlay_ok, wanted, guest_extent,
					captured, capture_extent, draw_rect, draw_linear, true, deferred);
				s_deferred_job_outstanding.store(false, std::memory_order_release);
				return result;
			};
		}
		s_step_cv.notify_all();
		// Step 3c: no wait for the result. Every path through the impl
		// presents the frame it was given — generation, or a step 3b
		// self-present on a decline — so a posted frame is taken by
		// construction and the answer is always true. (s_step_result is
		// still written by the worker; nothing reads it any more. The
		// next gate, WaitForPendingJob, or Shutdown's drain waits for
		// the job itself.)
		return true;
	}
} // namespace GSLsfg

#endif // ARMSX2_HAS_LSFG
