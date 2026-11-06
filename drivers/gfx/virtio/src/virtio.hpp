#pragma once

#include <queue>
#include <map>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <arch/mem_space.hpp>
#include <async/recurring-event.hpp>
#include <async/oneshot-event.hpp>
#include <async/mutex.hpp>
#include <async/result.hpp>
#include <core/drm/core.hpp>
#include <core/virtio/core.hpp>
#include <helix/ipc.hpp>

#include "spec.hpp"

struct Cmd;
struct ControlCommand;

// Allocates each BufferObject's backing as a dedicated, page-granular memory object.
// Dedicated memory objects are required since BufferObjects are mapped into clients (via the
// indirect memory of drm_core::File) and those mappings can outlive the BufferObject;
// the memory must hence never be reused for other allocations.
struct BackingPool final : arch::dma_pool {
	explicit BackingPool(arch::dma_realm *realm)
	: realm_{realm} { }

	arch::dma_ptr allocate(size_t size, size_t count, size_t align) override;
	void deallocate(arch::dma_ptr ptr, size_t size, size_t count, size_t align) override;

private:
	arch::dma_realm *realm_;
};

struct GfxDevice final : drm_core::Device, std::enable_shared_from_this<GfxDevice> {
	friend struct Cmd;

	struct FrameBuffer;

	struct ScanoutState {
		ScanoutState()
		: width(0), height(0) { };

		GfxDevice::FrameBuffer *fb;
		std::shared_ptr<drm_core::Blob> mode;
		int width;
		int height;
	};

	struct Configuration : drm_core::Configuration {
		Configuration(GfxDevice *device)
		: _device(device) { };

		bool capture(std::vector<drm_core::Assignment> assignment, std::unique_ptr<drm_core::AtomicState> &state) override;
		void dispose() override;
		void commit(std::unique_ptr<drm_core::AtomicState> state) override;

	private:
		async::detached _dispatch(std::unique_ptr<drm_core::AtomicState> state);

		GfxDevice *_device;
	};

	struct Plane : drm_core::Plane {
		Plane(GfxDevice *device, int id, PlaneType type);

		int scanoutId();

	private:
		int _scanoutId;
	};

	struct BufferObject final : drm_core::BufferObject, std::enable_shared_from_this<BufferObject> {
		// buf must be allocated by GfxDevice::allocateBacking(size).
		BufferObject(
		    GfxDevice *device, uint32_t id, arch::dma_buffer buf, size_t size,
		    uint32_t width, uint32_t height, bool is3D
		)
		: drm_core::BufferObject{width, height},
		  _device{device},
		  _resourceId{id},
		  _is3D{is3D},
		  _size{size},
		  dmaObject_{std::move(buf)} {
			assert(dmaObject_.size() >= _size);
		};

		~BufferObject();

		std::shared_ptr<drm_core::BufferObject> sharedBufferObject() override;
		size_t getSize() override;
		std::pair<helix::BorrowedDescriptor, uint64_t> getMemory() override;

		// Creates the 2D host resource of a dumb buffer and attaches its backing.
		static async::detached initHw2d(std::shared_ptr<BufferObject> self);
		// Marks the host resource as created (see wait()).
		void markCreated();
		// Waits until the host resource has been created.
		async::result<void> wait();

		uint32_t resourceId();
		bool is3D();
		arch::dma_buffer_view backing();

		// Busy tracking for DRM_IOCTL_VIRTGPU_WAIT: a BufferObject is busy while
		// fenced commands that reference it are in flight.
		void markBusy();
		void markIdle();
		bool isBusy();
		async::result<void> waitIdle();

	private:
		GfxDevice *_device;
		uint32_t _resourceId;
		bool _is3D;
		size_t _size;
		arch::dma_buffer dmaObject_;
		async::oneshot_event _jump;
		size_t _busyCount = 0;
		async::recurring_event _idleEvent;
	};

	// Per-File state: the host 3D context of the File (created lazily).
	struct FileState final : drm_core::FileDriverState {
		FileState(GfxDevice *device)
		: device{device} { }

		~FileState() override;

		GfxDevice *device;
		// Protects context creation and attachment of resources.
		async::mutex mutex;
		// Host context ID, 0 if the context has not been created yet.
		uint32_t contextId = 0;
		// Resources that are attached to the context.
		std::unordered_set<uint32_t> attachedResources;
	};

	struct CapsetInfo {
		uint32_t id;
		uint32_t maxVersion;
		uint32_t maxSize;
	};

	struct Connector : drm_core::Connector {
		Connector(GfxDevice *device);
	};

	struct Encoder : drm_core::Encoder {
		Encoder(GfxDevice *device);
	};

	struct Crtc final : drm_core::Crtc {
		Crtc(GfxDevice *device, int id, std::shared_ptr<Plane> plane);

		drm_core::Plane *primaryPlane() override;
		int scanoutId();
		// cursorPlane

	private:
		GfxDevice *_device;
		int _scanoutId;
		std::shared_ptr<Plane> _primaryPlane;
	};

	struct FrameBuffer final : drm_core::FrameBuffer {
		FrameBuffer(GfxDevice *device, std::shared_ptr<GfxDevice::BufferObject> bo);

		GfxDevice::BufferObject *getBufferObject();
		void notifyDirty() override;
		uint32_t getWidth() override;
		uint32_t getHeight() override;
		uint32_t getModifier() override {
			return DRM_FORMAT_MOD_LINEAR;
		}
		async::detached _xferAndFlush();

	private:
		std::shared_ptr<GfxDevice::BufferObject> _bo;
		GfxDevice *_device;
	};

	GfxDevice(std::unique_ptr<virtio_core::Transport> transport);

	arch::contiguous_pool &dmaPool() const {
		return _transport->memoryPool_;
	}

	arch::dma_space &dmaSpace() const {
		return _transport->dmaSpace_;
	}

	async::result<std::unique_ptr<drm_core::Configuration>> initialize();

	// Allocates page-aligned backing memory for a BufferObject of the given size.
	arch::dma_buffer allocateBacking(size_t size);

	// Posts a command to the control queue. The device processes commands in the order in which
	// they are posted. Fenced commands are only completed after the host executed them.
	// Returns once the command is posted, use ControlCommand::completed to wait for completion.
	async::result<void> postCommand(std::shared_ptr<ControlCommand> cmd, bool fenced = false);
	// Posts a command and waits for its completion. Returns the response type.
	async::result<uint32_t> executeCommand(std::shared_ptr<ControlCommand> cmd, bool fenced = false);

	std::unique_ptr<drm_core::FileDriverState> createFileDriverState() override;
	async::result<int> driverIoctl(drm_core::File &file, uint32_t command,
			std::span<char> arg, drm_core::UserMemory &user) override;
	std::unique_ptr<drm_core::Configuration> createConfiguration() override;
	std::pair<std::shared_ptr<drm_core::BufferObject>, uint32_t> createDumb(uint32_t width,
			uint32_t height, uint32_t bpp) override;
	std::shared_ptr<drm_core::FrameBuffer>
			createFrameBuffer(std::shared_ptr<drm_core::BufferObject> bo,
			uint32_t width, uint32_t height, uint32_t format, uint32_t pitch, uint32_t mod [[maybe_unused]]) override;

	//returns major, minor, patchlvl
	std::tuple<int, int, int> driverVersion() override;
	//returns name, desc, date
	std::tuple<std::string, std::string, std::string> driverInfo() override;

private:
	// Implementation of the virtgpu DRM uAPI (see virgl.cpp).
	async::result<int> _ioctlGetParam(std::span<char> arg, drm_core::UserMemory &user);
	async::result<int> _ioctlGetCaps(std::span<char> arg, drm_core::UserMemory &user);
	async::result<int> _ioctlResourceCreate(drm_core::File &file, FileState *state, std::span<char> arg);
	int _ioctlResourceInfo(drm_core::File &file, std::span<char> arg);
	int _ioctlMap(drm_core::File &file, std::span<char> arg);
	async::result<int> _ioctlExecbuffer(drm_core::File &file, FileState *state,
			std::span<char> arg, drm_core::UserMemory &user);
	async::result<int> _ioctlTransfer(drm_core::File &file, FileState *state,
			std::span<char> arg, bool toHost);
	async::result<int> _ioctlWait(drm_core::File &file, std::span<char> arg);

	async::result<void> _queryCapsets();
	async::result<const std::vector<char> *> _getCapset(const CapsetInfo &info, uint32_t version);
	async::result<bool> _ensureContext(FileState *state);
	async::result<bool> _attachResources(FileState *state,
			const std::vector<std::shared_ptr<BufferObject>> &bos);
	// Destroys the host resource and frees its backing once the host is done with it.
	async::detached _releaseResource(uint32_t resourceId, arch::dma_buffer backing);

	std::shared_ptr<Crtc> _theCrtcs[16];
	std::shared_ptr<Encoder> _theEncoders[16];
	std::shared_ptr<Plane> _thePlanes[16];
	std::shared_ptr<Connector> _activeConnectors[16];

	std::unique_ptr<virtio_core::Transport> _transport;
	std::unique_ptr<BackingPool> _backingPool;
	virtio_core::Queue *_controlQ;
	virtio_core::Queue *_cursorQ;
	bool _claimedDevice;
	// Resource IDs are never reused (FileState::attachedResources relies on this).
	uint32_t _nextResourceId = 1;

	// Serializes the construction of descriptor chains on the control queue.
	async::mutex _controlMutex;
	uint64_t _lastFenceId = 0;

	bool _virgl3D = false;
	std::vector<CapsetInfo> _capsets;
	// Maps (capset ID, version) to the capset data.
	std::map<std::pair<uint32_t, uint32_t>, std::vector<char>> _capsetCache;
	id_allocator<uint32_t> _contextIdAllocator;
};
