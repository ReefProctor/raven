#include "graphics/wayland_dmabuf.h"

#include "linux-dmabuf-v1-server-protocol.h"
#include "linux-drm-syncobj-v1-server-protocol.h"

#include <wayland-client.h>
#include <wayland-server.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <fcntl.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

constexpr uint64_t kAdvertisedMod = DRM_FORMAT_MOD_LINEAR;
constexpr uint64_t kOtherMod = 0x0300000000606014ULL;

struct FormatEntry {
	uint32_t format;
	uint32_t pad;
	uint64_t modifier;
};

struct MockServer {
	wl_display *display = nullptr;
	dev_t render_dev = 0;
	int render_fd = -1;
	std::atomic<bool> fail_next_create{false};
	std::atomic<uint32_t> created_count{0};
	std::atomic<uint32_t> failed_count{0};
	std::atomic<int32_t> live_buffers{0};
	std::atomic<int32_t> live_callbacks{0};
	std::atomic<bool> signal_on_detach{false};
	std::atomic<bool> release_signaled{false};
	int pending_rel_fd = -1;
	uint64_t pending_rel_point = 0;
	bool detached_null = false;
	std::thread signaler;
	~MockServer()
	{
		if (signaler.joinable())
			signaler.join();
		if (pending_rel_fd >= 0)
			::close(pending_rel_fd);
		if (render_fd >= 0)
			::close(render_fd);
	}
};

struct TimelineState {
	int fd = -1;
	~TimelineState()
	{
		if (fd >= 0)
			::close(fd);
	}
};

struct ParamsState {
	MockServer *server = nullptr;
	std::vector<int> fds;
	~ParamsState()
	{
		for (const int fd : fds)
			::close(fd);
	}
};

void send_feedback(MockServer &server, wl_resource *fb)
{
	wl_array dev_arr{};
	wl_array_init(&dev_arr);
	void *p = wl_array_add(&dev_arr, sizeof(dev_t));
	std::memcpy(p, &server.render_dev, sizeof(dev_t));
	zwp_linux_dmabuf_feedback_v1_send_main_device(fb, &dev_arr);

	const int fd = int(::syscall(SYS_memfd_create, "fmt-table", MFD_CLOEXEC));
	const FormatEntry entry{DRM_FORMAT_XRGB8888, 0, kAdvertisedMod};
	[[maybe_unused]] const auto w = ::write(fd, &entry, sizeof entry);
	zwp_linux_dmabuf_feedback_v1_send_format_table(fb, fd, sizeof entry);
	::close(fd);

	zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(fb, &dev_arr);
	wl_array_release(&dev_arr);

	wl_array idx{};
	wl_array_init(&idx);
	auto *i0 = static_cast<uint16_t *>(wl_array_add(&idx, sizeof(uint16_t)));
	*i0 = 0;
	zwp_linux_dmabuf_feedback_v1_send_tranche_formats(fb, &idx);
	wl_array_release(&idx);
	zwp_linux_dmabuf_feedback_v1_send_tranche_flags(fb, 0);
	zwp_linux_dmabuf_feedback_v1_send_tranche_done(fb);
	zwp_linux_dmabuf_feedback_v1_send_done(fb);
}

const struct zwp_linux_dmabuf_feedback_v1_interface kFeedbackIface = {
	[](wl_client *, wl_resource *res) { wl_resource_destroy(res); },
};

const struct wl_buffer_interface kBufferIface = {
	[](wl_client *, wl_resource *res) { wl_resource_destroy(res); },
};

const struct zwp_linux_buffer_params_v1_interface kParamsIface = {
	[](wl_client *, wl_resource *res) { wl_resource_destroy(res); },
	[](wl_client *, wl_resource *res, int32_t fd, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {
		static_cast<ParamsState *>(wl_resource_get_user_data(res))->fds.push_back(fd);
	},
	[](wl_client *client, wl_resource *res, int32_t, int32_t, uint32_t, uint32_t) {
		auto *st = static_cast<ParamsState *>(wl_resource_get_user_data(res));
		if (st->server->fail_next_create.load()) {
			st->server->failed_count.fetch_add(1);
			zwp_linux_buffer_params_v1_send_failed(res);
			return;
		}
		wl_resource *buf = wl_resource_create(client, &wl_buffer_interface, 1, 0);
		st->server->live_buffers.fetch_add(1);
		wl_resource_set_implementation(buf, &kBufferIface, st->server,
			[](wl_resource *r) { static_cast<MockServer *>(wl_resource_get_user_data(r))->live_buffers.fetch_sub(1); });
		st->server->created_count.fetch_add(1);
		zwp_linux_buffer_params_v1_send_created(res, buf);
	},
	[](wl_client *, wl_resource *res, uint32_t, int32_t, int32_t, uint32_t, uint32_t) {
		wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER, "create_immed must not be used");
	},
};

const struct zwp_linux_dmabuf_v1_interface kDmabufIface = {
	[](wl_client *, wl_resource *res) { wl_resource_destroy(res); },
	[](wl_client *client, wl_resource *res, uint32_t id) {
		auto *server = static_cast<MockServer *>(wl_resource_get_user_data(res));
		wl_resource *p = wl_resource_create(client, &zwp_linux_buffer_params_v1_interface, wl_resource_get_version(res), id);
		auto *st = new ParamsState{server, {}};
		wl_resource_set_implementation(p, &kParamsIface, st,
			[](wl_resource *r) { delete static_cast<ParamsState *>(wl_resource_get_user_data(r)); });
	},
	[](wl_client *client, wl_resource *res, uint32_t id) {
		auto *server = static_cast<MockServer *>(wl_resource_get_user_data(res));
		wl_resource *fb = wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface, wl_resource_get_version(res), id);
		wl_resource_set_implementation(fb, &kFeedbackIface, nullptr, nullptr);
		send_feedback(*server, fb);
	},
	[](wl_client *client, wl_resource *res, uint32_t id, wl_resource *) {
		auto *server = static_cast<MockServer *>(wl_resource_get_user_data(res));
		wl_resource *fb = wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface, wl_resource_get_version(res), id);
		wl_resource_set_implementation(fb, &kFeedbackIface, nullptr, nullptr);
		send_feedback(*server, fb);
	},
};

const struct wp_linux_drm_syncobj_timeline_v1_interface kTimelineIface = {
	[](wl_client *, wl_resource *res) { wl_resource_destroy(res); },
};

const struct wp_linux_drm_syncobj_surface_v1_interface kSyncSurfaceIface = {
	[](wl_client *, wl_resource *res) { wl_resource_destroy(res); },
	[](wl_client *, wl_resource *, wl_resource *, uint32_t, uint32_t) {},
	[](wl_client *, wl_resource *res, wl_resource *tl, uint32_t hi, uint32_t lo) {
		auto *server = static_cast<MockServer *>(wl_resource_get_user_data(res));
		auto *ts = static_cast<TimelineState *>(wl_resource_get_user_data(tl));
		if (server->pending_rel_fd >= 0)
			::close(server->pending_rel_fd);
		server->pending_rel_fd = ts && ts->fd >= 0 ? ::fcntl(ts->fd, F_DUPFD_CLOEXEC, 0) : -1;
		server->pending_rel_point = (uint64_t(hi) << 32) | uint64_t(lo);
	},
};

const struct wp_linux_drm_syncobj_manager_v1_interface kSyncMgrIface = {
	[](wl_client *, wl_resource *res) { wl_resource_destroy(res); },
	[](wl_client *client, wl_resource *res, uint32_t id, wl_resource *) {
		auto *server = static_cast<MockServer *>(wl_resource_get_user_data(res));
		wl_resource *s = wl_resource_create(client, &wp_linux_drm_syncobj_surface_v1_interface, wl_resource_get_version(res), id);
		wl_resource_set_implementation(s, &kSyncSurfaceIface, server, nullptr);
	},
	[](wl_client *client, wl_resource *res, uint32_t id, int32_t fd) {
		wl_resource *tl = wl_resource_create(client, &wp_linux_drm_syncobj_timeline_v1_interface, wl_resource_get_version(res), id);
		auto *ts = new TimelineState{fd};
		wl_resource_set_implementation(tl, &kTimelineIface, ts,
			[](wl_resource *r) { delete static_cast<TimelineState *>(wl_resource_get_user_data(r)); });
	},
};

const struct wl_interface kViewporterIface = {
	"wp_viewporter", 1, 0, nullptr, 0, nullptr,
};

const struct wl_surface_interface kSurfaceIface = {
	[](wl_client *, wl_resource *res) { wl_resource_destroy(res); },
	[](wl_client *, wl_resource *res, wl_resource *buf, int32_t, int32_t) {
		auto *server = static_cast<MockServer *>(wl_resource_get_user_data(res));
		server->detached_null = (buf == nullptr);
	},
	[](wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {},
	[](wl_client *client, wl_resource *res, uint32_t callback_id) {
		auto *server = static_cast<MockServer *>(wl_resource_get_user_data(res));
		wl_resource *cb = wl_resource_create(client, &wl_callback_interface, 1, callback_id);
		server->live_callbacks.fetch_add(1);
		wl_resource_set_implementation(cb, nullptr, server,
			[](wl_resource *r) { static_cast<MockServer *>(wl_resource_get_user_data(r))->live_callbacks.fetch_sub(1); });
	},
	[](wl_client *, wl_resource *, wl_resource *) {},
	[](wl_client *, wl_resource *, wl_resource *) {},
	[](wl_client *, wl_resource *res) {
		auto *server = static_cast<MockServer *>(wl_resource_get_user_data(res));
		if (server->detached_null && server->signal_on_detach.load() && server->pending_rel_fd >= 0 && server->render_fd >= 0) {
			server->detached_null = false;
			if (server->signaler.joinable())
				server->signaler.join();
			const int rel_fd = server->pending_rel_fd;
			const uint64_t pt = server->pending_rel_point;
			server->pending_rel_fd = -1;
			server->signaler = std::thread([server, rel_fd, pt] {
				std::this_thread::sleep_for(std::chrono::milliseconds(30));
				drm_syncobj_handle imp{};
				imp.fd = rel_fd;
				if (::ioctl(server->render_fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &imp) == 0) {
					server->release_signaled.store(true, std::memory_order_release);
					drm_syncobj_timeline_array sig{};
					sig.handles = uint64_t(uintptr_t(&imp.handle));
					sig.points = uint64_t(uintptr_t(&pt));
					sig.count_handles = 1;
					::ioctl(server->render_fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &sig);
					drm_syncobj_destroy dst{imp.handle, 0};
					::ioctl(server->render_fd, DRM_IOCTL_SYNCOBJ_DESTROY, &dst);
				}
				::close(rel_fd);
			});
		}
	},
	[](wl_client *, wl_resource *, int32_t) {},
	[](wl_client *, wl_resource *, int32_t) {},
	[](wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {},
	[](wl_client *, wl_resource *, int32_t, int32_t) {},
};

const struct wl_compositor_interface kCompositorIface = {
	[](wl_client *client, wl_resource *res, uint32_t id) {
		auto *server = static_cast<MockServer *>(wl_resource_get_user_data(res));
		wl_resource *s = wl_resource_create(client, &wl_surface_interface, wl_resource_get_version(res), id);
		wl_resource_set_implementation(s, &kSurfaceIface, server, nullptr);
	},
	[](wl_client *, wl_resource *, uint32_t) {},
};

bool find_timeline_render_node(dev_t &out_dev, int &out_fd)
{
	DIR *dir = ::opendir("/dev/dri");
	if (!dir)
		return false;
	bool found = false;
	while (dirent *ent = ::readdir(dir)) {
		if (std::strncmp(ent->d_name, "renderD", 7) != 0)
			continue;
		const std::string path = std::string("/dev/dri/") + ent->d_name;
		struct stat st{};
		if (::stat(path.c_str(), &st) != 0 || !S_ISCHR(st.st_mode))
			continue;
		const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		drm_get_cap cap{DRM_CAP_SYNCOBJ_TIMELINE, 0};
		const bool ok = ::ioctl(fd, DRM_IOCTL_GET_CAP, &cap) == 0 && cap.value != 0;
		if (ok) {
			out_dev = st.st_rdev;
			out_fd = fd;
			found = true;
			break;
		}
		::close(fd);
	}
	::closedir(dir);
	return found;
}

int make_memfd(size_t bytes)
{
	const int fd = int(::syscall(SYS_memfd_create, "dmabuf-test", MFD_CLOEXEC));
	if (fd < 0 || ::ftruncate(fd, off_t(bytes)) != 0) {
		if (fd >= 0)
			::close(fd);
		return -1;
	}
	return fd;
}

int open_dumb_card()
{
	DIR *dir = ::opendir("/dev/dri");
	if (!dir)
		return -1;
	int found = -1;
	while (dirent *ent = ::readdir(dir)) {
		if (std::strncmp(ent->d_name, "card", 4) != 0)
			continue;
		const std::string path = std::string("/dev/dri/") + ent->d_name;
		const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		drm_mode_create_dumb dumb{};
		dumb.width = 64;
		dumb.height = 64;
		dumb.bpp = 32;
		if (::ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) == 0) {
			drm_prime_handle prime{};
			prime.handle = dumb.handle;
			prime.flags = DRM_CLOEXEC | DRM_RDWR;
			const bool ok = ::ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime) == 0 && prime.fd >= 0;
			if (ok)
				::close(prime.fd);
			drm_mode_destroy_dumb destroy{dumb.handle};
			::ioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
			if (ok) {
				found = fd;
				break;
			}
		}
		::close(fd);
	}
	::closedir(dir);
	return found;
}

int make_dmabuf(int card_fd, uint32_t width, uint32_t height, uint32_t *out_stride = nullptr, size_t *out_size = nullptr)
{
	drm_mode_create_dumb dumb{};
	dumb.width = width;
	dumb.height = height;
	dumb.bpp = 32;
	if (::ioctl(card_fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) != 0)
		return -1;
	drm_prime_handle prime{};
	prime.handle = dumb.handle;
	prime.flags = DRM_CLOEXEC | DRM_RDWR;
	const int ret = ::ioctl(card_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime);
	drm_mode_destroy_dumb destroy{dumb.handle};
	::ioctl(card_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
	if (ret != 0 || prime.fd < 0)
		return -1;
	if (out_stride)
		*out_stride = dumb.pitch;
	if (out_size)
		*out_size = size_t(dumb.size);
	return prime.fd;
}

raven_vulkan_swapchain valid_record(uint32_t width, uint32_t height, uint32_t stride, size_t size)
{
	raven_vulkan_swapchain r{};
	r.window = 1;
	r.format = VK_FORMAT_B8G8R8A8_UNORM;
	r.width = width;
	r.height = height;
	r.count = 2;
	r.present_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
	r.dmabuf = 1;
	r.fourcc = DRM_FORMAT_XRGB8888;
	r.plane_count = 1;
	r.modifier = kAdvertisedMod;
	for (uint32_t i = 0; i < r.count; ++i) {
		r.sizes[i] = size;
		r.fds[i] = int(i);
		r.offsets[i][0] = 0;
		r.strides[i][0] = stride;
	}
	return r;
}

} // namespace

int main()
{
	MockServer server;
	if (!find_timeline_render_node(server.render_dev, server.render_fd)) {
		std::fprintf(stderr, "no /dev/dri/renderD* with timeline syncobj; skipping\n");
		return 77;
	}
	int sv[2]{-1, -1};
	if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		return 1;
	server.display = wl_display_create();
	wl_global_create(server.display, &zwp_linux_dmabuf_v1_interface, 4, &server,
		[](wl_client *client, void *data, uint32_t version, uint32_t id) {
			wl_resource *res = wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, int(version), id);
			wl_resource_set_implementation(res, &kDmabufIface, data, nullptr);
		});
	wl_global_create(server.display, &wp_linux_drm_syncobj_manager_v1_interface, 1, &server,
		[](wl_client *client, void *data, uint32_t version, uint32_t id) {
			wl_resource *res = wl_resource_create(client, &wp_linux_drm_syncobj_manager_v1_interface, int(version), id);
			wl_resource_set_implementation(res, &kSyncMgrIface, data, nullptr);
		});
	wl_global_create(server.display, &kViewporterIface, 1, &server,
		[](wl_client *client, void *, uint32_t version, uint32_t id) {
			wl_resource_create(client, &kViewporterIface, int(version), id);
		});
	wl_global_create(server.display, &wl_compositor_interface, 4, &server,
		[](wl_client *client, void *data, uint32_t version, uint32_t id) {
			wl_resource *res = wl_resource_create(client, &wl_compositor_interface, int(version), id);
			wl_resource_set_implementation(res, &kCompositorIface, data, nullptr);
		});
	wl_client_create(server.display, sv[0]);
	std::thread loop([&] { wl_display_run(server.display); });

	wl_display *client = wl_display_connect_to_fd(sv[1]);
	if (!client)
		return 2;

	int exit_code = 0;
	const int card_fd = open_dumb_card();
	if (card_fd < 0) {
		std::fprintf(stderr, "no /dev/dri/card* with dumb PRIME export; skipping\n");
		wl_display_disconnect(client);
		wl_display_terminate(server.display);
		loop.join();
		wl_display_destroy(server.display);
		return 77;
	}
	{
		raven::WaylandDmabuf dmabuf;
		if (!dmabuf.init(client)) {
			std::fprintf(stderr, "WaylandDmabuf::init failed\n");
			exit_code = 3;
		} else {
			constexpr uint32_t kW = 64, kH = 64;
			uint32_t kStride = kW * 4;
			size_t kSize = kStride * kH;
			{
				const int probe = make_dmabuf(card_fd, kW, kH, &kStride, &kSize);
				if (probe < 0) {
					std::fprintf(stderr, "FAIL: could not allocate test dmabuf\n");
					return 4;
				}
				::close(probe);
			}
			const auto fresh_fd = [&](int) { return make_dmabuf(card_fd, kW, kH); };
			const char *why = nullptr;

			// 1. Wrong stride: narrower than width * 4 must be rejected before Wayland sees it.
			auto bad_stride = valid_record(kW, kH, kStride - 4, kSize);
			if (dmabuf.create_swapchain(1, bad_stride, fresh_fd, &why) != nullptr) {
				std::fprintf(stderr, "FAIL: narrow stride was accepted\n");
				exit_code = 10;
			}
			// 2. Wrong stride: stride * height + offset exceeds backing fd size.
			auto huge_stride = valid_record(kW, kH, kStride * 2, kSize);
			if (dmabuf.create_swapchain(2, huge_stride, fresh_fd, &why) != nullptr) {
				std::fprintf(stderr, "FAIL: oversized stride was accepted\n");
				exit_code = 11;
			}
			// 3. Wrong offset: offset + stride * height exceeds backing fd size.
			auto bad_offset = valid_record(kW, kH, kStride, kSize);
			bad_offset.offsets[0][0] = 64;
			if (dmabuf.create_swapchain(3, bad_offset, fresh_fd, &why) != nullptr) {
				std::fprintf(stderr, "FAIL: out-of-bounds offset was accepted\n");
				exit_code = 12;
			}
			// 4. Unadvertised modifier rejected.
			auto bad_mod = valid_record(kW, kH, kStride, kSize);
			bad_mod.modifier = kOtherMod;
			if (dmabuf.create_swapchain(4, bad_mod, fresh_fd, &why) != nullptr) {
				std::fprintf(stderr, "FAIL: unadvertised modifier was accepted\n");
				exit_code = 13;
			}
			// 5. Invalid plane count rejected.
			auto bad_planes = valid_record(kW, kH, kStride, kSize);
			bad_planes.plane_count = 5;
			if (dmabuf.create_swapchain(5, bad_planes, fresh_fd, &why) != nullptr) {
				std::fprintf(stderr, "FAIL: invalid plane_count was accepted\n");
				exit_code = 14;
			}
			// 6. Invalid extent (0) rejected.
			auto bad_extent = valid_record(0, kH, kStride, kSize);
			if (dmabuf.create_swapchain(6, bad_extent, fresh_fd, &why) != nullptr) {
				std::fprintf(stderr, "FAIL: zero extent was accepted\n");
				exit_code = 15;
			}
			// 7. Non-seekable pipe fd rejected.
			auto pipe_rec = valid_record(kW, kH, kStride, kSize);
			if (dmabuf.create_swapchain(7, pipe_rec, [](int) {
				int p[2]{-1, -1};
				if (::pipe2(p, O_CLOEXEC) != 0)
					return -1;
				::close(p[1]);
				return p[0];
			}, &why) != nullptr) {
				std::fprintf(stderr, "FAIL: pipe fd was accepted\n");
				exit_code = 16;
			}
			// 7b. memfd (seekable, right size, but not a dma-buf) must be rejected.
			auto memfd_rec = valid_record(kW, kH, kStride, kSize);
			if (dmabuf.create_swapchain(71, memfd_rec, [&](int) { return make_memfd(kSize); }, &why) != nullptr) {
				std::fprintf(stderr, "FAIL: non-dmabuf memfd was accepted\n");
				exit_code = 26;
			}
			// 7c. Plane whose offset + stride * height > UINT32_MAX (while offset + stride <= fd_bytes) must be rejected.
			uint32_t big_stride = 0;
			size_t big_size = 0;
			const int big_probe = make_dmabuf(card_fd, 512, 256, &big_stride, &big_size);
			if (big_probe >= 0) {
				::close(big_probe);
				auto ovf_plane = valid_record(1, 16384, 4, big_size);
				ovf_plane.plane_count = 2;
				for (uint32_t i = 0; i < ovf_plane.count; ++i) {
					ovf_plane.offsets[i][0] = 0;
					ovf_plane.strides[i][0] = 4;
					ovf_plane.offsets[i][1] = 0;
					ovf_plane.strides[i][1] = 262144; // 262144 * 16384 == 2^32 > UINT32_MAX, <= 512 KiB single row
				}
				if (dmabuf.create_swapchain(72, ovf_plane, [&](int) { return make_dmabuf(card_fd, 512, 256); }, &why) != nullptr) {
					std::fprintf(stderr, "FAIL: plane with stride*height > UINT32_MAX was accepted\n");
					exit_code = 27;
				}
				// 7d. Plane with offset + stride > UINT32_MAX must be rejected.
				auto ovf_row = valid_record(kW, kH, kStride, kSize);
				ovf_row.offsets[0][0] = UINT32_MAX - 16;
				if (dmabuf.create_swapchain(73, ovf_row, fresh_fd, &why) != nullptr) {
					std::fprintf(stderr, "FAIL: plane with offset+stride > UINT32_MAX was accepted\n");
					exit_code = 28;
				}
			}
			// 8. Compositor sends zwp_linux_buffer_params_v1.failed: must return nullptr WITHOUT killing wl_display.
			server.fail_next_create.store(true);
			auto comp_fail = valid_record(kW, kH, kStride, kSize);
			if (dmabuf.create_swapchain(8, comp_fail, fresh_fd, &why) != nullptr) {
				std::fprintf(stderr, "FAIL: compositor-failed buffer was accepted\n");
				exit_code = 17;
			}
			if (wl_display_get_error(client) != 0) {
				std::fprintf(stderr, "FAIL: wl_display disconnected after params.failed (%d)\n", wl_display_get_error(client));
				exit_code = 18;
			}
			// 9. Subsequent valid create on the SAME wl_display must still succeed (connection intact!).
			server.fail_next_create.store(false);
			auto good = valid_record(kW, kH, kStride, kSize);
			auto sc = dmabuf.create_swapchain(9, good, fresh_fd, &why);
			if (!sc) {
				std::fprintf(stderr, "FAIL: valid swapchain after params.failed failed: %s\n", why ? why : "unknown");
				exit_code = 19;
			} else {
				std::vector<int> close_fds;
				bool release_host = false;
				dmabuf.destroy_swapchain(*sc, close_fds, release_host);
				for (const int fd : close_fds)
					::close(fd);
			}
			if (wl_display_get_error(client) != 0 || server.failed_count.load() == 0 || server.created_count.load() != 2) {
				std::fprintf(stderr, "FAIL: unexpected server counts failed=%u created=%u err=%d\n",
					server.failed_count.load(), server.created_count.load(), wl_display_get_error(client));
				exit_code = 20;
			}
			// 10. FIFO frame callback must expire after kFifoFrameTimeout if compositor never sends done.
			if (exit_code == 0) {
				wl_compositor *comp = nullptr;
				wl_registry *reg = wl_display_get_registry(client);
				static const wl_registry_listener reg_listener{
					[](void *data, wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
						if (std::strcmp(iface, wl_compositor_interface.name) == 0)
							*static_cast<wl_compositor **>(data) =
								static_cast<wl_compositor *>(wl_registry_bind(r, name, &wl_compositor_interface, std::min(ver, 4u)));
					},
					[](void *, wl_registry *, uint32_t) {},
				};
				wl_registry_add_listener(reg, &reg_listener, &comp);
				wl_display_roundtrip(client);
				wl_surface *surf = comp ? wl_compositor_create_surface(comp) : nullptr;
				auto fifo_rec = valid_record(kW, kH, kStride, kSize);
				fifo_rec.present_mode = VK_PRESENT_MODE_FIFO_KHR;
				auto fifo_sc = dmabuf.create_swapchain(10, fifo_rec, fresh_fd, &why);
				raven::HostSurface host{client, surf, raven::HostPlatform::wayland};
				if (!surf || !fifo_sc || !dmabuf.attach_surface(*fifo_sc, host)) {
					std::fprintf(stderr, "FAIL: fifo surface setup failed\n");
					exit_code = 21;
				} else {
					bool wake = false;
					const VkResult r0 = dmabuf.commit(*fifo_sc, 0, -1, wake);
					wl_display_roundtrip(client);
					if (r0 != VK_SUCCESS || !wake || !fifo_sc->frame_pending || server.live_callbacks.load() != 1) {
						std::fprintf(stderr, "FAIL: fifo commit did not arm frame callback (r=%d pending=%d cbs=%d)\n",
							int(r0), int(fifo_sc->frame_pending), server.live_callbacks.load());
						exit_code = 22;
					} else if (dmabuf.expire_frame_wait(*fifo_sc, fifo_sc->frame_deadline - std::chrono::milliseconds(1)) ||
						!fifo_sc->frame_pending) {
						std::fprintf(stderr, "FAIL: fifo frame wait expired before deadline\n");
						exit_code = 23;
					} else if (!dmabuf.expire_frame_wait(*fifo_sc, fifo_sc->frame_deadline) || fifo_sc->frame_pending ||
						fifo_sc->frame_callback != nullptr) {
						std::fprintf(stderr, "FAIL: fifo frame wait did not expire at deadline\n");
						exit_code = 24;
					} else if (dmabuf.commit(*fifo_sc, 1, -1, wake) != VK_SUCCESS || !fifo_sc->frame_pending ||
						!fifo_sc->frame_callback) {
						std::fprintf(stderr, "FAIL: second fifo commit failed after timeout expiry\n");
						exit_code = 25;
					}
					std::vector<int> close_fds;
					bool release_host = false;
					dmabuf.destroy_swapchain(*fifo_sc, close_fds, release_host);
					for (const int fd : close_fds)
						::close(fd);
				}
				// 11. destroy_swapchain must wait for a compositor release fence submitted after the detach commit.
				if (exit_code == 0 && surf) {
					auto rel_rec = valid_record(kW, kH, kStride, kSize);
					auto rel_sc = dmabuf.create_swapchain(11, rel_rec, fresh_fd, &why);
					if (!rel_sc || !dmabuf.attach_surface(*rel_sc, host)) {
						std::fprintf(stderr, "FAIL: release-wait setup failed\n");
						exit_code = 29;
					} else {
						bool wake = false;
						if (dmabuf.commit(*rel_sc, 0, -1, wake) != VK_SUCCESS) {
							std::fprintf(stderr, "FAIL: release-wait commit failed\n");
							exit_code = 30;
						} else {
							wl_display_roundtrip(client);
							server.release_signaled.store(false);
							server.signal_on_detach.store(true);
							std::vector<int> close_fds;
							bool release_host = false;
							dmabuf.destroy_swapchain(*rel_sc, close_fds, release_host);
							for (const int fd : close_fds)
								::close(fd);
							server.signal_on_detach.store(false);
							if (!server.release_signaled.load(std::memory_order_acquire)) {
								std::fprintf(stderr, "FAIL: destroy_swapchain returned before compositor signaled release\n");
								exit_code = 31;
							}
						}
					}
				}
				// 12. Partial create failure (image 0 valid, image 1 invalid) must not leak image 0's wl_buffer in the compositor.
				if (exit_code == 0) {
					auto partial_stride = valid_record(kW, kH, kStride, kSize);
					partial_stride.strides[1][0] = kStride - 4;
					if (dmabuf.create_swapchain(12, partial_stride, fresh_fd, &why) != nullptr) {
						std::fprintf(stderr, "FAIL: partial invalid stride was accepted\n");
						exit_code = 32;
					}
					auto partial_fd = valid_record(kW, kH, kStride, kSize);
					if (dmabuf.create_swapchain(13, partial_fd, [&](int idx) {
						return idx == 0 ? make_dmabuf(card_fd, kW, kH) : -1;
					}, &why) != nullptr) {
						std::fprintf(stderr, "FAIL: partial missing fd was accepted\n");
						exit_code = 33;
					}
					wl_display_roundtrip(client);
					if (server.live_buffers.load() != 0) {
						std::fprintf(stderr, "FAIL: partial create leaked %d wl_buffer(s) in compositor\n",
							server.live_buffers.load());
						exit_code = 34;
					}
				}
				if (surf)
					wl_surface_destroy(surf);
				if (comp)
					wl_compositor_destroy(comp);
				wl_registry_destroy(reg);
				wl_display_roundtrip(client);
			}
		}
	}

	::close(card_fd);
	wl_display_disconnect(client);
	wl_display_terminate(server.display);
	loop.join();
	wl_display_destroy(server.display);
	if (exit_code == 0)
		std::printf("PASS: wayland dmabuf guest validation and async params.create fallback\n");
	return exit_code;
}
