#pragma once

#include "desktop/presentation.h"
#include "graphics/vulkan_inprocess.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <vector>
#include <vulkan/vulkan_core.h>

struct wl_buffer;
struct wl_callback;
struct wl_display;
struct wl_event_queue;
struct wl_surface;
struct zwp_linux_dmabuf_v1;
struct wp_linux_drm_syncobj_manager_v1;
struct wp_linux_drm_syncobj_surface_v1;
struct wp_linux_drm_syncobj_timeline_v1;
struct wp_tearing_control_manager_v1;
struct wp_tearing_control_v1;

namespace raven {

// Direct Wayland linux-dmabuf presentation with explicit DRM syncobj synchronization, bypassing a host Vulkan device.
// All fields crossing from the guest are validated before any DRM ioctl or Wayland request.
class WaylandDmabuf {
public:
	struct Swapchain {
		uint64_t id = 0;
		uint64_t window = 0;
		VkExtent2D extent{};
		VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
		uint32_t count = 0;
		wl_surface *raw_surface = nullptr;
		std::array<wl_buffer *, RAVEN_VULKAN_SWAPCHAIN_IMAGES> buffers{};
		uint32_t acquire_handle = 0;
		wp_linux_drm_syncobj_timeline_v1 *acquire_tl = nullptr;
		uint64_t next_acq = 0;
		std::array<uint32_t, RAVEN_VULKAN_SWAPCHAIN_IMAGES> release_handles{};
		std::array<wp_linux_drm_syncobj_timeline_v1 *, RAVEN_VULKAN_SWAPCHAIN_IMAGES> release_tls{};
		std::array<int, RAVEN_VULKAN_SWAPCHAIN_IMAGES> release_efds{-1, -1, -1, -1, -1, -1, -1, -1};
		std::array<uint64_t, RAVEN_VULKAN_SWAPCHAIN_IMAGES> next_rel{};
		std::array<uint64_t, RAVEN_VULKAN_SWAPCHAIN_IMAGES> in_flight_acq{};
		std::array<uint64_t, RAVEN_VULKAN_SWAPCHAIN_IMAGES> in_flight_rel{};
		enum class Phase : uint8_t { idle, release, acquire };
		std::array<Phase, RAVEN_VULKAN_SWAPCHAIN_IMAGES> phase{};
		std::array<uint32_t, RAVEN_VULKAN_SWAPCHAIN_IMAGES> completed{};
		wl_callback *frame_callback = nullptr;
		bool frame_pending = false;
		std::chrono::steady_clock::time_point frame_deadline{};
		raven_vulkan_ring *ring = nullptr;
		uint32_t *bell = nullptr;
	};

	WaylandDmabuf() = default;
	~WaylandDmabuf();
	WaylandDmabuf(const WaylandDmabuf &) = delete;
	WaylandDmabuf &operator=(const WaylandDmabuf &) = delete;

	bool init(wl_display *host_display);
	bool ready() const { return initialized && !failed; }
	void fill_caps(uint32_t vk_format, raven_vulkan_dmabuf_caps &caps) const;

	// Validates guest parameters and imports dma-buf images and DRM syncobj timelines.
	std::unique_ptr<Swapchain> create_swapchain(uint64_t id, const raven_vulkan_swapchain &record,
		const std::function<int(int)> &take_fd, const char **reason);

	// Attaches per-surface syncobj/tearing objects lazily once the window is shown.
	bool attach_surface(Swapchain &sc, const HostSurface &host);
	bool has_surface(void *raw_surface) const;

	// Commits one image with explicit acquire/release points. Takes ownership of sync_fd (>= 0).
	VkResult commit(Swapchain &sc, uint32_t image, int sync_fd, bool &wake_monitor);

	static constexpr auto kFifoFrameTimeout = std::chrono::milliseconds(100);

	// Releases one image immediately without committing (for example while the window is hidden).
	static void publish_free(Swapchain &sc, uint32_t image);

	// Cancels a pending FIFO frame callback once its deadline passes so hidden or occluded windows do not hang.
	bool expire_frame_wait(Swapchain &sc, std::chrono::steady_clock::time_point now);

	// Detaches any on-screen buffer and cancels pending FIFO callbacks before waiting for release.
	void detach_swapchain(Swapchain &sc);

	// Waits bounded for all in-flight release and acquire points. Safe to call without presenter lock once removed from shown.
	void wait_swapchain_idle(const Swapchain &sc) const;

	// Tears down buffers and syncobjs, returning release_efds for deferred close. Waits for in-flight points when wait is true.
	void destroy_swapchain(Swapchain &sc, std::vector<int> &deferred_close_fds, bool &release_host_surface, bool wait = true);

	// Processes a signaled release_efd for one image. Returns true if the image became idle.
	bool handle_release_efd(Swapchain &sc, uint32_t image);

	// Wayland display/queue accessors for the monitor thread.
	wl_display *host_display() const { return display; }
	wl_event_queue *event_queue() const { return queue; }

private:
	struct SurfaceState {
		wl_surface *wrapped = nullptr;
		wp_linux_drm_syncobj_surface_v1 *sync_surface = nullptr;
		wp_tearing_control_v1 *tearing = nullptr;
		std::mutex *commit_lock = nullptr;
		uint32_t refs = 0;
		uint32_t hint = 0;
		uint64_t owner = 0;
	};

	bool create_timeline(uint32_t &handle, wp_linux_drm_syncobj_timeline_v1 *&tl);
	void destroy_timeline(uint32_t &handle, wp_linux_drm_syncobj_timeline_v1 *&tl);
	bool point_signaled(uint32_t handle, uint64_t point) const;
	bool arm_eventfd(uint32_t handle, uint64_t point, int efd) const;
	void wait_points(const uint32_t *handles, const uint64_t *points, uint32_t count, int64_t deadline_ns) const;

	wl_display *display = nullptr;
	wl_event_queue *queue = nullptr;
	zwp_linux_dmabuf_v1 *dmabuf = nullptr;
	wp_linux_drm_syncobj_manager_v1 *syncobj_mgr = nullptr;
	wp_tearing_control_manager_v1 *tearing_mgr = nullptr;
	int drm_fd = -1;
	uint32_t scratch_syncobj = 0;
	int64_t drm_major = -1;
	int64_t drm_minor = -1;
	std::vector<uint64_t> xrgb8888_modifiers;
	std::map<wl_surface *, SurfaceState> surfaces;
	bool initialized = false;
	bool failed = false;
};

}
