// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#ifdef __APPLE__

#include <string>
#include <optional>

struct WindowInfo;

/// Helper functions for things that need Objective-C
namespace CocoaTools
{
	bool CreateMetalLayer(WindowInfo* wi);
	void DestroyMetalLayer(WindowInfo* wi);

	/// LSFG step 3w (two-layer split): like CreateMetalLayer, but for the
	/// generated-frame layer layered above the game view's own. On success
	/// the retained CAMetalLayer is in wi->surface_handle (release it with
	/// DestroyMetalLayer, exactly like the main layer); wi is otherwise a
	/// copy of the main window's WindowInfo. Only iOS has a generated-frame
	/// view; everywhere else this returns false and frame generation keeps
	/// presenting generated frames through the main swap chain.
	bool CreateGenMetalLayer(WindowInfo* wi);

	/// LSFG step 3z (two-layer display sync, slice c): the generated-frame
	/// layer starts hidden (step 3w) and only alternates on screen while
	/// frame generation is actually presenting generated frames through
	/// the second chain. GSLsfg enables the toggle when it adopts the
	/// second chain and disables it on shutdown / single-chain fallback;
	/// the presenter notes each generated present's issue time so the
	/// frontend's display-link tick can phase the hidden toggle to the
	/// refresh grid. Both are no-ops where there is no generated-frame
	/// view (macOS). Callable from any thread; neither blocks.
	void SetGenLayerDisplayToggleEnabled(bool enabled);
	void NoteGenFramePresented();
	std::optional<float> GetViewRefreshRate(const WindowInfo& wi);

	/// Mark an NSMenu as the help menu
	void MarkHelpMenu(void* menu);
	/// Returns the bundle path.
	std::optional<std::string> GetBundlePath();
	/// Get the bundle path to the actual application without any translocation fun
	std::optional<std::string> GetNonTranslocatedBundlePath();
	/// Move the given file to the trash, and return the path to its new location
	std::optional<std::string> MoveToTrash(std::string_view file);
	/// Launch the given application once this one quits
	bool DelayedLaunch(std::string_view file);
	/// Open a Finder window to the given URL
	bool ShowInFinder(std::string_view file);
	/// Get the path to the resources directory of the current application
	std::optional<std::string> GetResourcePath();

	/// Create a window
	void* CreateWindow(std::string_view title, uint32_t width, uint32_t height);
	/// Destroy a window
	void DestroyWindow(void* window);
	/// Make a WindowInfo from the given window
	void GetWindowInfoFromWindow(WindowInfo* wi, void* window);
	/// Run cocoa event loop
	void RunCocoaEventLoop(bool wait_forever = false);
	/// Posts an event to the main telling `RunCocoaEventLoop(true)` to exit
	void StopMainThreadEventLoop();
} // namespace CocoaTools

#endif // __APPLE__
