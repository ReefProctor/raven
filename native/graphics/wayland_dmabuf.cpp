#include "graphics/wayland_dmabuf.h"

#include "linux-dmabuf-v1-client-protocol.h"
#include "linux-drm-syncobj-v1-client-protocol.h"
#ifdef RAVEN_WAYLAND_TEARING_CONTROL
#include "tearing-control-v1-client-protocol.h"
#endif

#include <wayland-client.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <linux/magic.h>
#include <string>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <unistd.h>

namespace raven {

namespace {

constexpr uint32_t kMaxDimension = 16384;
constexpr uint32_t kMaxStride = kMaxDimension * 16;
constexpr uint64_t kMaxBufferBytes = uint64_t(1) << 34;

bool format_to_fourcc(uint32_t vk_format, uint32_t &fourcc)
{
	if (vk_format == VK_FORMAT_B8G8R8A8_UNORM || vk_format == VK_FORMAT_B8G8R8A8_SRGB) {
		fourcc = DRM_FORMAT_XRGB8888;
		return true;
	}
	return false;
}

uint64_t monotonic_ns()
{
	timespec ts{};
	::clock_gettime(CLOCK_MONOTONIC, &ts);
	return uint64_t(ts.tv_sec) * 1000000000ULL + uint64_t(ts.tv_nsec);
}

int drm_ioctl(int fd, unsigned long request, void *arg)
{
	int ret;
	do {
		ret = ::ioctl(fd, request, arg);
	} while (ret < 0 && errno == EINTR);
	return ret;
}

int open_render_node(dev_t target)
{
	DIR *dir = ::opendir("/dev/dri");
	if (!dir)
		return -1;
	int found = -1;
	while (dirent *ent = ::readdir(dir)) {
		if (std::strncmp(ent->d_name, "renderD", 7) != 0)
			continue;
		const std::string path = std::string("/dev/dri/") + ent->d_name;
		struct stat st{};
		if (::stat(path.c_str(), &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == target) {
			found = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
			break;
		}
	}
	::closedir(dir);
	return found;
}

void drain_eventfd(int efd)
{
	uint64_t value = 0;
	while (::read(efd, &value, sizeof value) == sizeof value) {
	}
}

bool is_dmabuf_fd(int fd)
{
	struct statfs fs{};
	return ::fstatfs(fd, &fs) == 0 && static_cast<unsigned long>(fs.f_type) == DMA_BUF_MAGIC;
}

struct FormatTableEntry {
	uint32_t format;
	uint32_t pad;
	uint64_t modifier;
};
static_assert(sizeof(FormatTableEntry) == 16);

struct FeedbackCollector {
	dev_t main_device = 0;
	bool has_main_device = false;
	const FormatTableEntry *table = nullptr;
	size_t table_bytes = 0;
	size_t table_entries = 0;
	std::vector<uint64_t> xrgb8888;
	bool done = false;

	~FeedbackCollector()
	{
		if (table && table != MAP_FAILED)
			::munmap(const_cast<FormatTableEntry *>(table), table_bytes);
	}
};

} // namespace

WaylandDmabuf::~WaylandDmabuf()
{
	for (auto &[raw, st] : surfaces) {
		if (st.tearing) {
#ifdef RAVEN_WAYLAND_TEARING_CONTROL
			wp_tearing_control_v1_destroy(st.tearing);
#endif
		}
		if (st.sync_surface)
			wp_linux_drm_syncobj_surface_v1_destroy(st.sync_surface);
		if (st.wrapped)
			wl_proxy_wrapper_destroy(st.wrapped);
	}
	surfaces.clear();
#ifdef RAVEN_WAYLAND_TEARING_CONTROL
	if (tearing_mgr)
		wp_tearing_control_manager_v1_destroy(tearing_mgr);
#endif
	if (syncobj_mgr)
		wp_linux_drm_syncobj_manager_v1_destroy(syncobj_mgr);
	if (dmabuf)
		zwp_linux_dmabuf_v1_destroy(dmabuf);
	if (display)
		wl_display_flush(display);
	if (queue)
		wl_event_queue_destroy(queue);
	if (drm_fd >= 0) {
		if (scratch_syncobj) {
			drm_syncobj_destroy d{scratch_syncobj, 0};
			drm_ioctl(drm_fd, DRM_IOCTL_SYNCOBJ_DESTROY, &d);
		}
		::close(drm_fd);
	}
}

bool WaylandDmabuf::init(wl_display *host_display)
{
	if (initialized || failed)
		return ready();
	if (!host_display) {
		failed = true;
		return false;
	}
	display = host_display;
	queue = wl_display_create_queue(display);
	if (!queue) {
		failed = true;
		return false;
	}
	auto *wrapped_display = static_cast<wl_display *>(wl_proxy_create_wrapper(display));
	if (!wrapped_display) {
		failed = true;
		return false;
	}
	wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrapped_display), queue);
	wl_registry *registry = wl_display_get_registry(wrapped_display);
	struct RegistryState {
		WaylandDmabuf *self;
		bool has_viewporter = false;
	} reg_state{this, false};
	static const wl_registry_listener reg_listener{
		[](void *data, wl_registry *reg, uint32_t name, const char *iface, uint32_t version) {
			auto &st = *static_cast<RegistryState *>(data);
			if (std::strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0 && version >= 4)
				st.self->dmabuf = static_cast<zwp_linux_dmabuf_v1 *>(
					wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, std::min(version, 4u)));
			else if (std::strcmp(iface, wp_linux_drm_syncobj_manager_v1_interface.name) == 0)
				st.self->syncobj_mgr = static_cast<wp_linux_drm_syncobj_manager_v1 *>(
					wl_registry_bind(reg, name, &wp_linux_drm_syncobj_manager_v1_interface, 1));
			else if (std::strcmp(iface, "wp_viewporter") == 0)
				st.has_viewporter = true;
#ifdef RAVEN_WAYLAND_TEARING_CONTROL
			else if (std::strcmp(iface, wp_tearing_control_manager_v1_interface.name) == 0)
				st.self->tearing_mgr = static_cast<wp_tearing_control_manager_v1 *>(
					wl_registry_bind(reg, name, &wp_tearing_control_manager_v1_interface, 1));
#endif
		},
		[](void *, wl_registry *, uint32_t) {},
	};
	wl_registry_add_listener(registry, &reg_listener, &reg_state);
	const int rt1 = wl_display_roundtrip_queue(display, queue);
	wl_registry_destroy(registry);
	wl_proxy_wrapper_destroy(wrapped_display);
	if (rt1 < 0 || !dmabuf || !syncobj_mgr || !reg_state.has_viewporter) {
		failed = true;
		return false;
	}

	FeedbackCollector collector;
	zwp_linux_dmabuf_feedback_v1 *fb = zwp_linux_dmabuf_v1_get_default_feedback(dmabuf);
	static const zwp_linux_dmabuf_feedback_v1_listener fb_listener{
		[](void *data, zwp_linux_dmabuf_feedback_v1 *) { static_cast<FeedbackCollector *>(data)->done = true; },
		[](void *data, zwp_linux_dmabuf_feedback_v1 *, int32_t fd, uint32_t size) {
			auto &c = *static_cast<FeedbackCollector *>(data);
			if (c.table && c.table != MAP_FAILED) {
				::munmap(const_cast<FormatTableEntry *>(c.table), c.table_bytes);
				c.table = nullptr;
				c.table_bytes = 0;
				c.table_entries = 0;
			}
			if (size >= sizeof(FormatTableEntry)) {
				void *mapped = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
				if (mapped != MAP_FAILED) {
					c.table = static_cast<const FormatTableEntry *>(mapped);
					c.table_bytes = size;
					c.table_entries = size / sizeof(FormatTableEntry);
				}
			}
			::close(fd);
		},
		[](void *data, zwp_linux_dmabuf_feedback_v1 *, wl_array *device) {
			auto &c = *static_cast<FeedbackCollector *>(data);
			if (device->size == sizeof(dev_t)) {
				std::memcpy(&c.main_device, device->data, sizeof(dev_t));
				c.has_main_device = true;
			}
		},
		[](void *, zwp_linux_dmabuf_feedback_v1 *) {},
		[](void *, zwp_linux_dmabuf_feedback_v1 *, wl_array *) {},
		[](void *data, zwp_linux_dmabuf_feedback_v1 *, wl_array *indices) {
			auto &c = *static_cast<FeedbackCollector *>(data);
			if (!c.table)
				return;
			const size_t n = indices->size / sizeof(uint16_t);
			const auto *idx = static_cast<const uint16_t *>(indices->data);
			for (size_t i = 0; i < n; ++i) {
				if (idx[i] >= c.table_entries)
					continue;
				const auto &entry = c.table[idx[i]];
				if (entry.format != DRM_FORMAT_XRGB8888 || entry.modifier == DRM_FORMAT_MOD_INVALID)
					continue;
				if (std::find(c.xrgb8888.begin(), c.xrgb8888.end(), entry.modifier) == c.xrgb8888.end())
					c.xrgb8888.push_back(entry.modifier);
			}
		},
		[](void *, zwp_linux_dmabuf_feedback_v1 *, uint32_t) {},
	};
	zwp_linux_dmabuf_feedback_v1_add_listener(fb, &fb_listener, &collector);
	const int rt2 = wl_display_roundtrip_queue(display, queue);
	zwp_linux_dmabuf_feedback_v1_destroy(fb);
	wl_display_flush(display);
	if (rt2 < 0 || !collector.done || !collector.has_main_device || collector.xrgb8888.empty()) {
		failed = true;
		return false;
	}

	drm_fd = open_render_node(collector.main_device);
	if (drm_fd < 0) {
		failed = true;
		return false;
	}
	drm_get_cap cap{DRM_CAP_SYNCOBJ_TIMELINE, 0};
	if (drm_ioctl(drm_fd, DRM_IOCTL_GET_CAP, &cap) != 0 || cap.value == 0) {
		failed = true;
		return false;
	}
	drm_syncobj_create create{0, 0};
	if (drm_ioctl(drm_fd, DRM_IOCTL_SYNCOBJ_CREATE, &create) != 0 || !create.handle) {
		failed = true;
		return false;
	}
	scratch_syncobj = create.handle;
	drm_major = int64_t(major(collector.main_device));
	drm_minor = int64_t(minor(collector.main_device));
	xrgb8888_modifiers = std::move(collector.xrgb8888);
	initialized = true;
	return true;
}

void WaylandDmabuf::fill_caps(uint32_t vk_format, raven_vulkan_dmabuf_caps &caps) const
{
	caps = {};
	uint32_t fourcc = 0;
	if (!ready() || !format_to_fourcc(vk_format, fourcc) || xrgb8888_modifiers.empty())
		return;
	caps.eligible = 1;
	caps.fourcc = fourcc;
	caps.drm_major = drm_major;
	caps.drm_minor = drm_minor;
	const uint32_t n = uint32_t(std::min<size_t>(xrgb8888_modifiers.size(), RAVEN_VULKAN_DMABUF_MAX_MODIFIERS));
	caps.modifier_count = n;
	for (uint32_t i = 0; i < n; ++i)
		caps.modifiers[i] = xrgb8888_modifiers[i];
}

bool WaylandDmabuf::create_timeline(uint32_t &handle, wp_linux_drm_syncobj_timeline_v1 *&tl)
{
	drm_syncobj_create create{0, 0};
	if (drm_ioctl(drm_fd, DRM_IOCTL_SYNCOBJ_CREATE, &create) != 0 || !create.handle)
		return false;
	drm_syncobj_handle exp{};
	exp.handle = create.handle;
	exp.fd = -1;
	if (drm_ioctl(drm_fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &exp) != 0 || exp.fd < 0) {
		drm_syncobj_destroy d{create.handle, 0};
		drm_ioctl(drm_fd, DRM_IOCTL_SYNCOBJ_DESTROY, &d);
		return false;
	}
	tl = wp_linux_drm_syncobj_manager_v1_import_timeline(syncobj_mgr, exp.fd);
	::close(exp.fd);
	if (!tl) {
		drm_syncobj_destroy d{create.handle, 0};
		drm_ioctl(drm_fd, DRM_IOCTL_SYNCOBJ_DESTROY, &d);
		return false;
	}
	handle = create.handle;
	return true;
}

void WaylandDmabuf::destroy_timeline(uint32_t &handle, wp_linux_drm_syncobj_timeline_v1 *&tl)
{
	if (tl) {
		wp_linux_drm_syncobj_timeline_v1_destroy(tl);
		tl = nullptr;
	}
	if (handle) {
		drm_syncobj_destroy d{handle, 0};
		drm_ioctl(drm_fd, DRM_IOCTL_SYNCOBJ_DESTROY, &d);
		handle = 0;
	}
}

bool WaylandDmabuf::point_signaled(uint32_t handle, uint64_t point) const
{
	drm_syncobj_timeline_wait wait{};
	wait.handles = uint64_t(uintptr_t(&handle));
	wait.points = uint64_t(uintptr_t(&point));
	wait.timeout_nsec = 0;
	wait.count_handles = 1;
	wait.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
	return drm_ioctl(drm_fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &wait) == 0;
}

bool WaylandDmabuf::arm_eventfd(uint32_t handle, uint64_t point, int efd) const
{
	drm_syncobj_eventfd ev{};
	ev.handle = handle;
	ev.flags = 0;
	ev.point = point;
	ev.fd = efd;
	return drm_ioctl(drm_fd, DRM_IOCTL_SYNCOBJ_EVENTFD, &ev) == 0;
}

void WaylandDmabuf::wait_points(const uint32_t *handles, const uint64_t *points, uint32_t count, int64_t deadline_ns) const
{
	if (!count)
		return;
	drm_syncobj_timeline_wait wait{};
	wait.handles = uint64_t(uintptr_t(handles));
	wait.points = uint64_t(uintptr_t(points));
	wait.timeout_nsec = deadline_ns;
	wait.count_handles = count;
	// Wait for future compositor fences too; without WAIT_FOR_SUBMIT the kernel returns EINVAL before a fence exists.
	wait.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
	drm_ioctl(drm_fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &wait);
}

std::unique_ptr<WaylandDmabuf::Swapchain> WaylandDmabuf::create_swapchain(uint64_t id, const raven_vulkan_swapchain &record,
	const std::function<int(int)> &take_fd, const char **reason)
{
	const auto reject = [&](const char *why) -> std::unique_ptr<Swapchain> {
		if (reason)
			*reason = why;
		return nullptr;
	};
	if (!ready())
		return reject("dmabuf host not initialized");
	uint32_t expected_fourcc = 0;
	if (!format_to_fourcc(record.format, expected_fourcc) || record.fourcc != expected_fourcc)
		return reject("unsupported dmabuf format");
	if (record.present_mode != VK_PRESENT_MODE_IMMEDIATE_KHR && record.present_mode != VK_PRESENT_MODE_FIFO_KHR)
		return reject("unsupported dmabuf present mode");
	if (record.width == 0 || record.width > kMaxDimension || record.height == 0 || record.height > kMaxDimension)
		return reject("invalid dmabuf extent");
	if (record.count < 2 || record.count > RAVEN_VULKAN_SWAPCHAIN_IMAGES)
		return reject("invalid dmabuf image count");
	if (record.plane_count == 0 || record.plane_count > RAVEN_VULKAN_DMABUF_MAX_PLANES)
		return reject("invalid dmabuf plane count");
	if (record.modifier == DRM_FORMAT_MOD_INVALID ||
		std::find(xrgb8888_modifiers.begin(), xrgb8888_modifiers.end(), record.modifier) == xrgb8888_modifiers.end())
		return reject("unadvertised dmabuf modifier");

	auto sc = std::make_unique<Swapchain>();
	sc->id = id;
	sc->window = record.window;
	sc->extent = {record.width, record.height};
	sc->mode = VkPresentModeKHR(record.present_mode);
	sc->count = record.count;

	auto cleanup = [&]() {
		for (uint32_t i = 0; i < sc->count; ++i) {
			if (sc->buffers[i])
				wl_buffer_destroy(sc->buffers[i]);
			destroy_timeline(sc->release_handles[i], sc->release_tls[i]);
			if (sc->release_efds[i] >= 0)
				::close(sc->release_efds[i]);
		}
		destroy_timeline(sc->acquire_handle, sc->acquire_tl);
		wl_display_flush(display);
	};

	if (!create_timeline(sc->acquire_handle, sc->acquire_tl)) {
		cleanup();
		return reject("failed to create acquire syncobj timeline");
	}
	struct CreateResult {
		wl_buffer *buffer = nullptr;
		bool done = false;
	};
	static const zwp_linux_buffer_params_v1_listener params_listener{
		[](void *data, zwp_linux_buffer_params_v1 *, wl_buffer *buf) {
			auto &r = *static_cast<CreateResult *>(data);
			r.buffer = buf;
			r.done = true;
		},
		[](void *data, zwp_linux_buffer_params_v1 *) {
			auto &r = *static_cast<CreateResult *>(data);
			r.buffer = nullptr;
			r.done = true;
		},
	};
	std::array<zwp_linux_buffer_params_v1 *, RAVEN_VULKAN_SWAPCHAIN_IMAGES> pending_params{};
	std::array<CreateResult, RAVEN_VULKAN_SWAPCHAIN_IMAGES> results{};
	bool any_create_sent = false;
	auto destroy_params = [&]() {
		if (any_create_sent) {
			// Roundtrip before destroying params so wl_buffers already created by the compositor are collected and destroyed.
			wl_display_roundtrip_queue(display, queue);
			any_create_sent = false;
			for (uint32_t i = 0; i < sc->count; ++i)
				if (results[i].buffer && !sc->buffers[i]) {
					sc->buffers[i] = results[i].buffer;
					results[i].buffer = nullptr;
				}
		}
		for (uint32_t i = 0; i < sc->count; ++i)
			if (pending_params[i]) {
				zwp_linux_buffer_params_v1_destroy(pending_params[i]);
				pending_params[i] = nullptr;
			}
	};
	for (uint32_t i = 0; i < record.count; ++i) {
		const int fd = take_fd(record.fds[i]);
		if (fd < 0) {
			destroy_params();
			cleanup();
			return reject("failed to import guest dmabuf fd");
		}
		if (!is_dmabuf_fd(fd)) {
			::close(fd);
			destroy_params();
			cleanup();
			return reject("fd is not a dma-buf");
		}
		// dma-buf fds report their exact backing size via lseek(SEEK_END); non-seekable fds fail with ESPIPE.
		const off_t actual_size = ::lseek(fd, 0, SEEK_END);
		if (actual_size <= 0 || uint64_t(actual_size) > kMaxBufferBytes) {
			::close(fd);
			destroy_params();
			cleanup();
			return reject("invalid dmabuf fd size");
		}
		if (record.sizes[i] == 0 || record.sizes[i] > uint64_t(actual_size)) {
			::close(fd);
			destroy_params();
			cleanup();
			return reject("dmabuf size exceeds backing fd");
		}
		const uint64_t fd_bytes = uint64_t(actual_size);
		bool planes_valid = true;
		for (uint32_t p = 0; p < record.plane_count; ++p) {
			const uint32_t stride = record.strides[i][p];
			const uint32_t offset = record.offsets[i][p];
			const uint64_t end_row = uint64_t(offset) + uint64_t(stride);
			const uint64_t end_plane = uint64_t(offset) + uint64_t(stride) * uint64_t(record.height);
			// Mirror KWin's LinuxDmaBufV1ClientBuffer::test() bounds to avoid a fatal out_of_bounds protocol error.
			if (stride == 0 || stride > kMaxStride || uint64_t(offset) >= fd_bytes ||
				end_row > UINT32_MAX || end_plane > UINT32_MAX) {
				planes_valid = false;
				break;
			}
			if (p == 0) {
				if (stride < record.width * 4u || end_plane > fd_bytes) {
					planes_valid = false;
					break;
				}
			} else if (end_row > fd_bytes) {
				planes_valid = false;
				break;
			}
		}
		if (!planes_valid) {
			::close(fd);
			destroy_params();
			cleanup();
			return reject("invalid dmabuf plane stride or offset");
		}

		zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params(dmabuf);
		if (!params) {
			::close(fd);
			destroy_params();
			cleanup();
			return reject("failed to create dmabuf params");
		}
		pending_params[i] = params;
		zwp_linux_buffer_params_v1_add_listener(params, &params_listener, &results[i]);
		const uint32_t mod_hi = uint32_t(record.modifier >> 32);
		const uint32_t mod_lo = uint32_t(record.modifier & 0xffffffffu);
		for (uint32_t p = 0; p < record.plane_count; ++p)
			zwp_linux_buffer_params_v1_add(params, fd, p, record.offsets[i][p], record.strides[i][p], mod_hi, mod_lo);
		// Use async create (not create_immed) so a compositor-rejected buffer falls back without disconnecting the shared display.
		zwp_linux_buffer_params_v1_create(params, int32_t(record.width), int32_t(record.height), expected_fourcc, 0);
		any_create_sent = true;
		::close(fd);
		if (!create_timeline(sc->release_handles[i], sc->release_tls[i])) {
			destroy_params();
			cleanup();
			return reject("failed to create release syncobj timeline");
		}
		sc->release_efds[i] = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
		if (sc->release_efds[i] < 0) {
			destroy_params();
			cleanup();
			return reject("failed to create release eventfd");
		}
	}
	const int rt = wl_display_roundtrip_queue(display, queue);
	any_create_sent = false;
	destroy_params();
	bool all_created = rt >= 0;
	for (uint32_t i = 0; i < record.count; ++i) {
		sc->buffers[i] = results[i].buffer;
		if (!results[i].done || !results[i].buffer)
			all_created = false;
	}
	if (!all_created) {
		cleanup();
		return reject("compositor rejected dmabuf buffer");
	}
	wl_display_flush(display);
	return sc;
}

bool WaylandDmabuf::attach_surface(Swapchain &sc, const HostSurface &host)
{
	if (sc.raw_surface)
		return true;
	if (!ready() || host.platform != HostPlatform::wayland || host.display != display || !host.surface)
		return false;
	auto *raw = static_cast<wl_surface *>(host.surface);
	auto [it, inserted] = surfaces.try_emplace(raw);
	auto &st = it->second;
	if (inserted) {
		st.wrapped = static_cast<wl_surface *>(wl_proxy_create_wrapper(raw));
		if (!st.wrapped) {
			surfaces.erase(it);
			return false;
		}
		wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(st.wrapped), queue);
		st.sync_surface = wp_linux_drm_syncobj_manager_v1_get_surface(syncobj_mgr, raw);
		if (!st.sync_surface) {
			wl_proxy_wrapper_destroy(st.wrapped);
			surfaces.erase(it);
			return false;
		}
#ifdef RAVEN_WAYLAND_TEARING_CONTROL
		if (tearing_mgr)
			st.tearing = wp_tearing_control_manager_v1_get_tearing_control(tearing_mgr, raw);
#endif
		st.commit_lock = host.surface_lock;
		st.hint = 0;
	}
	++st.refs;
	sc.raw_surface = raw;
	return true;
}

bool WaylandDmabuf::has_surface(void *raw_surface) const
{
	return surfaces.contains(static_cast<wl_surface *>(raw_surface));
}

void WaylandDmabuf::publish_free(Swapchain &sc, uint32_t image)
{
	if (!sc.ring || image >= sc.count)
		return;
	const uint32_t done = ++sc.completed[image];
	std::atomic_ref(sc.ring->image_free[image]).store(done, std::memory_order_release);
	std::atomic_ref(sc.ring->free_seq).fetch_add(1, std::memory_order_release);
	::syscall(SYS_futex, &sc.ring->free_seq, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
}

VkResult WaylandDmabuf::commit(Swapchain &sc, uint32_t image, int sync_fd, bool &wake_monitor)
{
	wake_monitor = false;
	if (image >= sc.count || !sc.raw_surface) {
		if (sync_fd >= 0)
			::close(sync_fd);
		return VK_ERROR_SURFACE_LOST_KHR;
	}
	const auto it = surfaces.find(sc.raw_surface);
	if (it == surfaces.end()) {
		if (sync_fd >= 0)
			::close(sync_fd);
		return VK_ERROR_SURFACE_LOST_KHR;
	}
	if (sc.phase[image] != Swapchain::Phase::idle) {
		// Untrusted guest presented an image that is still in flight; reject without corrupting its release timeline.
		if (sync_fd >= 0)
			::close(sync_fd);
		return VK_ERROR_OUT_OF_DATE_KHR;
	}

	const uint64_t acq_pt = ++sc.next_acq;
	if (sync_fd >= 0) {
		drm_syncobj_handle imp{};
		imp.handle = scratch_syncobj;
		imp.flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE;
		imp.fd = sync_fd;
		const int imp_ret = drm_ioctl(drm_fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &imp);
		::close(sync_fd);
		if (imp_ret != 0)
			return VK_ERROR_DEVICE_LOST;
		drm_syncobj_transfer xfer{};
		xfer.src_handle = scratch_syncobj;
		xfer.dst_handle = sc.acquire_handle;
		xfer.src_point = 0;
		xfer.dst_point = acq_pt;
		if (drm_ioctl(drm_fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &xfer) != 0)
			return VK_ERROR_DEVICE_LOST;
	} else {
		drm_syncobj_timeline_array sig{};
		sig.handles = uint64_t(uintptr_t(&sc.acquire_handle));
		sig.points = uint64_t(uintptr_t(&acq_pt));
		sig.count_handles = 1;
		if (drm_ioctl(drm_fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &sig) != 0)
			return VK_ERROR_DEVICE_LOST;
	}

	const uint64_t rel_pt = ++sc.next_rel[image];
	drain_eventfd(sc.release_efds[image]);
	if (!arm_eventfd(sc.release_handles[image], rel_pt, sc.release_efds[image]))
		return VK_ERROR_DEVICE_LOST;
	sc.in_flight_acq[image] = acq_pt;
	sc.in_flight_rel[image] = rel_pt;
	sc.phase[image] = Swapchain::Phase::release;

	auto &st = it->second;
	std::unique_lock<std::mutex> commit_guard;
	if (st.commit_lock)
		commit_guard = std::unique_lock<std::mutex>(*st.commit_lock);

#ifdef RAVEN_WAYLAND_TEARING_CONTROL
	if (st.tearing) {
		const uint32_t wanted_hint = sc.mode == VK_PRESENT_MODE_IMMEDIATE_KHR
			? WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC
			: WP_TEARING_CONTROL_V1_PRESENTATION_HINT_VSYNC;
		if (st.hint != wanted_hint) {
			wp_tearing_control_v1_set_presentation_hint(st.tearing, wanted_hint);
			st.hint = wanted_hint;
		}
	}
#endif
	if (sc.mode == VK_PRESENT_MODE_FIFO_KHR) {
		if (sc.frame_callback) {
			wl_callback_destroy(sc.frame_callback);
			sc.frame_callback = nullptr;
		}
		sc.frame_callback = wl_surface_frame(st.wrapped);
		static const wl_callback_listener frame_listener{
			[](void *data, wl_callback *cb, uint32_t) {
				auto *swapchain = static_cast<Swapchain *>(data);
				if (swapchain->frame_callback == cb)
					swapchain->frame_callback = nullptr;
				wl_callback_destroy(cb);
				swapchain->frame_pending = false;
				swapchain->frame_deadline = {};
				if (swapchain->bell) {
					std::atomic_ref(*swapchain->bell).fetch_add(1, std::memory_order_release);
					::syscall(SYS_futex, swapchain->bell, FUTEX_WAKE, 1, nullptr, nullptr, 0);
				}
			},
		};
		wl_callback_add_listener(sc.frame_callback, &frame_listener, &sc);
		sc.frame_pending = true;
		sc.frame_deadline = std::chrono::steady_clock::now() + kFifoFrameTimeout;
		wake_monitor = true;
	}

	wl_surface_attach(st.wrapped, sc.buffers[image], 0, 0);
	wl_surface_damage_buffer(st.wrapped, 0, 0, int32_t(sc.extent.width), int32_t(sc.extent.height));
	wp_linux_drm_syncobj_surface_v1_set_acquire_point(st.sync_surface, sc.acquire_tl, uint32_t(acq_pt >> 32), uint32_t(acq_pt));
	wp_linux_drm_syncobj_surface_v1_set_release_point(st.sync_surface, sc.release_tls[image], uint32_t(rel_pt >> 32), uint32_t(rel_pt));
	wl_surface_commit(st.wrapped);
	st.owner = sc.id;
	wl_display_flush(display);
	return VK_SUCCESS;
}

bool WaylandDmabuf::expire_frame_wait(Swapchain &sc, std::chrono::steady_clock::time_point now)
{
	if (!sc.frame_pending || now < sc.frame_deadline)
		return false;
	if (sc.frame_callback) {
		wl_callback_destroy(sc.frame_callback);
		sc.frame_callback = nullptr;
	}
	sc.frame_pending = false;
	sc.frame_deadline = {};
	return true;
}

bool WaylandDmabuf::handle_release_efd(Swapchain &sc, uint32_t image)
{
	if (image >= sc.count || sc.release_efds[image] < 0)
		return false;
	drain_eventfd(sc.release_efds[image]);
	if (sc.phase[image] == Swapchain::Phase::release) {
		// Compositors can drop a pending buffer and signal release before the guest GPU finishes rendering it.
		if (!point_signaled(sc.acquire_handle, sc.in_flight_acq[image])) {
			sc.phase[image] = Swapchain::Phase::acquire;
			if (arm_eventfd(sc.acquire_handle, sc.in_flight_acq[image], sc.release_efds[image]))
				return false;
		}
		sc.phase[image] = Swapchain::Phase::idle;
		publish_free(sc, image);
		return true;
	}
	if (sc.phase[image] == Swapchain::Phase::acquire) {
		sc.phase[image] = Swapchain::Phase::idle;
		publish_free(sc, image);
		return true;
	}
	return false;
}

void WaylandDmabuf::detach_swapchain(Swapchain &sc)
{
	if (sc.frame_callback) {
		wl_callback_destroy(sc.frame_callback);
		sc.frame_callback = nullptr;
	}
	sc.frame_pending = false;
	sc.frame_deadline = {};
	// Detach any on-screen buffer owned by this swap chain so the compositor signals its release point.
	if (sc.raw_surface) {
		const auto it = surfaces.find(sc.raw_surface);
		if (it != surfaces.end() && (it->second.refs <= 1 || it->second.owner == sc.id) && it->second.wrapped) {
			std::unique_lock<std::mutex> commit_guard;
			if (it->second.commit_lock)
				commit_guard = std::unique_lock<std::mutex>(*it->second.commit_lock);
			wl_surface_attach(it->second.wrapped, nullptr, 0, 0);
			wl_surface_commit(it->second.wrapped);
			wl_display_flush(display);
		}
	}
}

void WaylandDmabuf::wait_swapchain_idle(const Swapchain &sc) const
{
	std::array<uint32_t, RAVEN_VULKAN_SWAPCHAIN_IMAGES + 1> handles{};
	std::array<uint64_t, RAVEN_VULKAN_SWAPCHAIN_IMAGES + 1> points{};
	uint32_t count = 0;
	uint64_t max_acq = 0;
	for (uint32_t i = 0; i < sc.count; ++i) {
		if (sc.phase[i] == Swapchain::Phase::release && sc.release_handles[i]) {
			handles[count] = sc.release_handles[i];
			points[count] = sc.in_flight_rel[i];
			++count;
		}
		if (sc.phase[i] != Swapchain::Phase::idle && sc.in_flight_acq[i] > max_acq)
			max_acq = sc.in_flight_acq[i];
	}
	if (max_acq && sc.acquire_handle) {
		handles[count] = sc.acquire_handle;
		points[count] = max_acq;
		++count;
	}
	if (!count)
		return;
	constexpr auto kRetireWait = std::chrono::milliseconds(150);
	const int64_t deadline = int64_t(monotonic_ns() + uint64_t(std::chrono::nanoseconds(kRetireWait).count()));
	wait_points(handles.data(), points.data(), count, deadline);
}

void WaylandDmabuf::destroy_swapchain(Swapchain &sc, std::vector<int> &deferred_close_fds, bool &release_host_surface, bool wait)
{
	release_host_surface = false;
	if (wait) {
		detach_swapchain(sc);
		wait_swapchain_idle(sc);
	}
	for (uint32_t i = 0; i < sc.count; ++i)
		sc.phase[i] = Swapchain::Phase::idle;
	if (sc.raw_surface) {
		const auto it = surfaces.find(sc.raw_surface);
		if (it != surfaces.end()) {
			auto &st = it->second;
			if (st.refs > 0)
				--st.refs;
			if (st.refs == 0) {
				std::unique_lock<std::mutex> commit_guard;
				if (st.commit_lock)
					commit_guard = std::unique_lock<std::mutex>(*st.commit_lock);
#ifdef RAVEN_WAYLAND_TEARING_CONTROL
				if (st.tearing)
					wp_tearing_control_v1_destroy(st.tearing);
#endif
				if (st.sync_surface)
					wp_linux_drm_syncobj_surface_v1_destroy(st.sync_surface);
				if (st.wrapped)
					wl_proxy_wrapper_destroy(st.wrapped);
				surfaces.erase(it);
				release_host_surface = true;
			}
		}
		sc.raw_surface = nullptr;
	}
	for (uint32_t i = 0; i < sc.count; ++i) {
		if (sc.buffers[i]) {
			wl_buffer_destroy(sc.buffers[i]);
			sc.buffers[i] = nullptr;
		}
		destroy_timeline(sc.release_handles[i], sc.release_tls[i]);
		if (sc.release_efds[i] >= 0) {
			deferred_close_fds.push_back(sc.release_efds[i]);
			sc.release_efds[i] = -1;
		}
	}
	destroy_timeline(sc.acquire_handle, sc.acquire_tl);
	if (display)
		wl_display_flush(display);
}

}
