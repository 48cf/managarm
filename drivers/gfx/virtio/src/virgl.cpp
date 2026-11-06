// Implementation of the virtio_gpu DRM uAPI (virtgpu_drm.h) for 3D acceleration via virgl.
//
// Only the subset that is used by Mesa's virgl driver is supported: no blob resources,
// no context initialization (i.e., only the default virgl context type), and no fence FDs
// (we report driver version 0.0, so Mesa falls back to DRM_IOCTL_VIRTGPU_WAIT).

#include <errno.h>
#include <print>
#include <string.h>

// virtio.hpp includes libdrm's drm.h, which must come before Linux' virtgpu_drm.h
// (the latter includes Linux' drm.h which shares the include guard but does not know about managarm).
#include "src/virtio.hpp"
#include "src/commands.hpp"
#include "src/spec.hpp"

#include <drm/virtgpu_drm.h>
#include <linux/virtio_gpu.h>

namespace {

constexpr bool logVirgl = false;

// Upper bounds that protect the driver from absurd requests.
constexpr size_t maxCommandSize = size_t{16} << 20;
constexpr size_t maxBoHandles = size_t{1} << 16;
constexpr size_t maxResourceSize = size_t{1} << 30;

// Userspace may have been built against an older or newer version of a struct;
// missing fields read as zero (this matches what Linux does).
template<typename T>
T loadArg(std::span<char> arg) {
	T value{};
	memcpy(&value, arg.data(), std::min(sizeof(T), arg.size()));
	return value;
}

template<typename T>
void storeArg(std::span<char> arg, const T &value) {
	memcpy(arg.data(), &value, std::min(sizeof(T), arg.size()));
}

std::shared_ptr<GfxDevice::BufferObject> resolveBo(drm_core::File &file, uint32_t handle) {
	auto bo = file.resolveHandle(handle);
	if(!bo)
		return nullptr;
	return std::static_pointer_cast<GfxDevice::BufferObject>(bo->sharedBufferObject());
}

// Keeps the BOs busy (and alive) until the fenced command completes.
async::detached retireFenced(std::shared_ptr<ControlCommand> cmd,
		std::vector<std::shared_ptr<GfxDevice::BufferObject>> bos, const char *what) {
	co_await cmd->completed.wait();
	if(cmd->responseType() != VIRTIO_GPU_RESP_OK_NODATA)
		std::println("\e[31mgfx/virtio: {} failed with {}\e[39m", what, responseName(cmd->responseType()));
	for(auto &bo : bos)
		bo->markIdle();
}

} // namespace

// ----------------------------------------------------------------
// Capsets and contexts.
// ----------------------------------------------------------------

async::result<void> GfxDevice::_queryCapsets() {
	auto numCapsets = static_cast<uint32_t>(_transport->space().load(spec::cfg::numCapsets));

	for(uint32_t i = 0; i < numCapsets; i++) {
		auto cmd = makeCommand<virtio_gpu_get_capset_info>(this, VIRTIO_GPU_CMD_GET_CAPSET_INFO,
				sizeof(virtio_gpu_resp_capset_info));
		cmd->request<virtio_gpu_get_capset_info>()->capset_index = i;

		auto type = co_await executeCommand(cmd);
		if(type != VIRTIO_GPU_RESP_OK_CAPSET_INFO) {
			std::println("\e[31mgfx/virtio: GET_CAPSET_INFO({}) failed with {}\e[39m",
					i, responseName(type));
			continue;
		}

		auto resp = cmd->response<virtio_gpu_resp_capset_info>();
		std::println("gfx/virtio: Capset {}: ID {}, max version {}, max size {}",
				i, resp->capset_id, resp->capset_max_version, resp->capset_max_size);
		_capsets.push_back({resp->capset_id, resp->capset_max_version, resp->capset_max_size});
	}
}

async::result<const std::vector<char> *> GfxDevice::_getCapset(const CapsetInfo &info, uint32_t version) {
	auto key = std::make_pair(info.id, version);
	if(auto it = _capsetCache.find(key); it != _capsetCache.end())
		co_return &it->second;

	auto cmd = makeCommand<virtio_gpu_get_capset>(this, VIRTIO_GPU_CMD_GET_CAPSET,
			sizeof(virtio_gpu_resp_capset) + info.maxSize);
	auto req = cmd->request<virtio_gpu_get_capset>();
	req->capset_id = info.id;
	req->capset_version = version;

	auto type = co_await executeCommand(cmd);
	if(type != VIRTIO_GPU_RESP_OK_CAPSET) {
		std::println("\e[31mgfx/virtio: GET_CAPSET(ID {}, version {}) failed with {}\e[39m",
				info.id, version, responseName(type));
		co_return nullptr;
	}

	auto data = cmd->response<char>() + sizeof(virtio_gpu_resp_capset);
	// If a concurrent request already filled the cache, try_emplace() keeps the existing entry.
	auto [it, inserted] = _capsetCache.try_emplace(key, data, data + info.maxSize);
	co_return &it->second;
}

// Must be called with state->mutex held.
async::result<bool> GfxDevice::_ensureContext(FileState *state) {
	if(state->contextId)
		co_return true;

	auto id = _contextIdAllocator.allocate();

	auto cmd = makeCommand<virtio_gpu_ctx_create>(this, VIRTIO_GPU_CMD_CTX_CREATE);
	auto req = cmd->request<virtio_gpu_ctx_create>();
	req->hdr.ctx_id = id;
	// context_init = 0 selects the default context type (virgl).
	constexpr const char *name = "managarm";
	req->nlen = strlen(name);
	memcpy(req->debug_name, name, req->nlen);

	auto type = co_await executeCommand(cmd);
	if(type != VIRTIO_GPU_RESP_OK_NODATA) {
		std::println("\e[31mgfx/virtio: CTX_CREATE failed with {}\e[39m", responseName(type));
		_contextIdAllocator.free(id);
		co_return false;
	}

	if(logVirgl)
		std::println("gfx/virtio: Created context {}", id);
	state->contextId = id;
	co_return true;
}

async::result<bool> GfxDevice::_attachResources(FileState *state,
		const std::vector<std::shared_ptr<BufferObject>> &bos) {
	co_await state->mutex.async_lock();

	if(!co_await _ensureContext(state)) {
		state->mutex.unlock();
		co_return false;
	}

	for(auto &bo : bos) {
		if(state->attachedResources.contains(bo->resourceId()))
			continue;

		auto cmd = makeCommand<virtio_gpu_ctx_resource>(this, VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE);
		auto req = cmd->request<virtio_gpu_ctx_resource>();
		req->hdr.ctx_id = state->contextId;
		req->resource_id = bo->resourceId();

		// No need to wait: the device processes commands in order.
		co_await postCommand(cmd);
		state->attachedResources.insert(bo->resourceId());
	}

	state->mutex.unlock();
	co_return true;
}

GfxDevice::FileState::~FileState() {
	if(!contextId)
		return;

	[] (GfxDevice *device, uint32_t contextId) -> async::detached {
		auto cmd = makeCommand<virtio_gpu_ctx_destroy>(device, VIRTIO_GPU_CMD_CTX_DESTROY);
		cmd->header()->ctx_id = contextId;

		auto type = co_await device->executeCommand(cmd);
		if(type != VIRTIO_GPU_RESP_OK_NODATA)
			std::println("\e[31mgfx/virtio: CTX_DESTROY failed with {}\e[39m", responseName(type));
		device->_contextIdAllocator.free(contextId);
	}(device, contextId);
}

std::unique_ptr<drm_core::FileDriverState> GfxDevice::createFileDriverState() {
	return std::make_unique<FileState>(this);
}

// ----------------------------------------------------------------
// ioctls.
// ----------------------------------------------------------------

async::result<int> GfxDevice::driverIoctl(drm_core::File &file, uint32_t command,
		std::span<char> arg, drm_core::UserMemory &user) {
	auto state = file.driverState<FileState>();
	assert(state);

	switch(_IOC_NR(command) - DRM_COMMAND_BASE) {
		case DRM_VIRTGPU_GETPARAM:
			co_return co_await _ioctlGetParam(arg, user);
		case DRM_VIRTGPU_GET_CAPS:
			co_return co_await _ioctlGetCaps(arg, user);
		case DRM_VIRTGPU_RESOURCE_CREATE:
			co_return co_await _ioctlResourceCreate(file, state, arg);
		case DRM_VIRTGPU_RESOURCE_INFO:
			co_return _ioctlResourceInfo(file, arg);
		case DRM_VIRTGPU_MAP:
			co_return _ioctlMap(file, arg);
		case DRM_VIRTGPU_EXECBUFFER:
			co_return co_await _ioctlExecbuffer(file, state, arg, user);
		case DRM_VIRTGPU_TRANSFER_TO_HOST:
			co_return co_await _ioctlTransfer(file, state, arg, true);
		case DRM_VIRTGPU_TRANSFER_FROM_HOST:
			co_return co_await _ioctlTransfer(file, state, arg, false);
		case DRM_VIRTGPU_WAIT:
			co_return co_await _ioctlWait(file, arg);
		// We do not advertise VIRTGPU_PARAM_RESOURCE_BLOB and VIRTGPU_PARAM_CONTEXT_INIT.
		case DRM_VIRTGPU_RESOURCE_CREATE_BLOB:
		case DRM_VIRTGPU_CONTEXT_INIT:
			co_return EINVAL;
		default:
			std::println("\e[31mgfx/virtio: Unknown driver ioctl 0x{:x}\e[39m", command);
			co_return EINVAL;
	}
}

async::result<int> GfxDevice::_ioctlGetParam(std::span<char> arg, drm_core::UserMemory &user) {
	auto args = loadArg<drm_virtgpu_getparam>(arg);

	// Like Linux, we only write an int (even though the field is 64-bit wide).
	int value;
	switch(args.param) {
		case VIRTGPU_PARAM_3D_FEATURES:
			value = _virgl3D;
			break;
		case VIRTGPU_PARAM_CAPSET_QUERY_FIX:
			value = 1;
			break;
		case VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs:
			value = 0;
			for(auto &info : _capsets)
				if(info.id < 32)
					value |= 1 << info.id;
			break;
		case VIRTGPU_PARAM_RESOURCE_BLOB:
		case VIRTGPU_PARAM_HOST_VISIBLE:
		case VIRTGPU_PARAM_CROSS_DEVICE:
		case VIRTGPU_PARAM_CONTEXT_INIT:
		case VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME:
			value = 0;
			break;
		default:
			co_return EINVAL;
	}

	if(logVirgl)
		std::println("gfx/virtio: GETPARAM({}) -> {}", args.param, value);

	if(!co_await user.copyOut(args.value, &value, sizeof(value)))
		co_return EFAULT;
	co_return 0;
}

async::result<int> GfxDevice::_ioctlGetCaps(std::span<char> arg, drm_core::UserMemory &user) {
	auto args = loadArg<drm_virtgpu_get_caps>(arg);

	if(_capsets.empty())
		co_return ENOSYS;

	const CapsetInfo *info = nullptr;
	for(auto &candidate : _capsets) {
		if(candidate.id == args.cap_set_id) {
			info = &candidate;
			break;
		}
	}
	if(!info || args.cap_set_ver > info->maxVersion)
		co_return EINVAL;

	auto data = co_await _getCapset(*info, args.cap_set_ver);
	if(!data)
		co_return EIO;

	auto size = std::min<size_t>(args.size, data->size());
	if(logVirgl)
		std::println("gfx/virtio: GET_CAPS(ID {}, version {}) -> {} bytes",
				args.cap_set_id, args.cap_set_ver, size);

	if(!co_await user.copyOut(args.addr, data->data(), size))
		co_return EFAULT;
	co_return 0;
}

async::result<int> GfxDevice::_ioctlResourceCreate(drm_core::File &file, FileState *state,
		std::span<char> arg) {
	if(!_virgl3D)
		co_return ENODEV;

	auto args = loadArg<drm_virtgpu_resource_create>(arg);

	size_t size = args.size ? args.size : 0x1000;
	if(size > maxResourceSize)
		co_return ENOMEM;
	size = (size + 0xFFF) & ~size_t{0xFFF};

	auto id = _nextResourceId++;
	auto bo = std::make_shared<BufferObject>(this, id, allocateBacking(size), size,
			args.width, args.height, true);

	auto cmd = makeCommand<virtio_gpu_resource_create_3d>(this, VIRTIO_GPU_CMD_RESOURCE_CREATE_3D);
	auto req = cmd->request<virtio_gpu_resource_create_3d>();
	req->resource_id = id;
	req->target = args.target;
	req->format = args.format;
	req->bind = args.bind;
	req->width = args.width;
	req->height = args.height;
	req->depth = args.depth;
	req->array_size = args.array_size;
	req->last_level = args.last_level;
	req->nr_samples = args.nr_samples;
	req->flags = args.flags;

	// Like on Linux, the creation is fenced and the BO is busy until the host retired the fence,
	// i.e., until all previously submitted work has completed. Mesa relies on this: without
	// fence FDs, it implements fences by creating a resource after a submission and waiting on it.
	// Since the host keeps processing subsequent commands while the fence is pending, we do not
	// wait for the fence here (errors are only logged, as on Linux).
	bo->markBusy();
	co_await postCommand(cmd, true);
	retireFenced(cmd, {bo}, "RESOURCE_CREATE_3D");

	if(!co_await Cmd::attachBacking(id, bo->backing(), this))
		co_return ENOMEM;
	bo->markCreated();

	if(!co_await _attachResources(state, {bo}))
		co_return EINVAL;

	auto handle = file.createHandle(bo);

	if(logVirgl)
		std::println("gfx/virtio: RESOURCE_CREATE(target {}, format {}, bind 0x{:x}, {}x{}x{}, size {})"
				" -> handle {}, resource {}", args.target, args.format, args.bind,
				args.width, args.height, args.depth, size, handle, id);

	args.bo_handle = handle;
	args.res_handle = id;
	storeArg(arg, args);
	co_return 0;
}

int GfxDevice::_ioctlResourceInfo(drm_core::File &file, std::span<char> arg) {
	auto args = loadArg<drm_virtgpu_resource_info>(arg);

	auto bo = resolveBo(file, args.bo_handle);
	if(!bo)
		return ENOENT;

	args.res_handle = bo->resourceId();
	args.size = bo->getSize();
	args.blob_mem = 0;
	storeArg(arg, args);
	return 0;
}

int GfxDevice::_ioctlMap(drm_core::File &file, std::span<char> arg) {
	auto args = loadArg<drm_virtgpu_map>(arg);

	if(!resolveBo(file, args.handle))
		return ENOENT;
	auto offset = file.mappingOffset(args.handle);
	if(!offset)
		return ENOMEM;

	args.offset = *offset;
	storeArg(arg, args);
	return 0;
}

async::result<int> GfxDevice::_ioctlExecbuffer(drm_core::File &file, FileState *state,
		std::span<char> arg, drm_core::UserMemory &user) {
	if(!_virgl3D)
		co_return ENOSYS;

	auto args = loadArg<drm_virtgpu_execbuffer>(arg);

	// Fence FDs, rings and syncobjs are not supported (and not advertised).
	if(args.flags || args.num_in_syncobjs || args.num_out_syncobjs) {
		std::println("\e[31mgfx/virtio: Unsupported EXECBUFFER flags 0x{:x} / syncobjs\e[39m",
				args.flags);
		co_return EINVAL;
	}
	if(args.size > maxCommandSize || args.num_bo_handles > maxBoHandles)
		co_return EINVAL;

	std::vector<uint32_t> handles(args.num_bo_handles);
	if(!co_await user.copyIn(args.bo_handles, handles.data(), handles.size() * sizeof(uint32_t)))
		co_return EFAULT;

	std::vector<std::shared_ptr<BufferObject>> bos;
	bos.reserve(handles.size());
	for(auto handle : handles) {
		auto bo = resolveBo(file, handle);
		if(!bo)
			co_return ENOENT;
		bos.push_back(std::move(bo));
	}

	auto cmd = makeCommand<virtio_gpu_cmd_submit>(this, VIRTIO_GPU_CMD_SUBMIT_3D);
	if(args.size) {
		cmd->payload = arch::dma_buffer{&dmaPool(), args.size};
		if(!co_await user.copyIn(args.command, cmd->payload.data(), args.size))
			co_return EFAULT;
	}

	if(!co_await _attachResources(state, bos))
		co_return EINVAL;

	auto req = cmd->request<virtio_gpu_cmd_submit>();
	req->hdr.ctx_id = state->contextId;
	req->size = args.size;

	for(auto &bo : bos)
		bo->markBusy();
	co_await postCommand(cmd, true);
	retireFenced(std::move(cmd), std::move(bos), "SUBMIT_3D");
	co_return 0;
}

async::result<int> GfxDevice::_ioctlTransfer(drm_core::File &file, FileState *state,
		std::span<char> arg, bool toHost) {
	if(!_virgl3D)
		co_return ENODEV;

	// drm_virtgpu_3d_transfer_{to,from}_host have the same layout.
	static_assert(sizeof(drm_virtgpu_3d_transfer_to_host) == sizeof(drm_virtgpu_3d_transfer_from_host));
	auto args = loadArg<drm_virtgpu_3d_transfer_to_host>(arg);

	auto bo = resolveBo(file, args.bo_handle);
	if(!bo)
		co_return ENOENT;

	std::vector<std::shared_ptr<BufferObject>> bos{bo};
	if(!co_await _attachResources(state, bos))
		co_return EINVAL;

	auto cmd = makeCommand<virtio_gpu_transfer_host_3d>(this,
			toHost ? VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D : VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D);
	auto req = cmd->request<virtio_gpu_transfer_host_3d>();
	req->hdr.ctx_id = state->contextId;
	req->box = {
		.x = args.box.x, .y = args.box.y, .z = args.box.z,
		.w = args.box.w, .h = args.box.h, .d = args.box.d,
	};
	req->offset = args.offset;
	req->resource_id = bo->resourceId();
	req->level = args.level;
	req->stride = args.stride;
	req->layer_stride = args.layer_stride;

	bo->markBusy();
	co_await postCommand(cmd, true);
	retireFenced(std::move(cmd), std::move(bos),
			toHost ? "TRANSFER_TO_HOST_3D" : "TRANSFER_FROM_HOST_3D");
	co_return 0;
}

async::result<int> GfxDevice::_ioctlWait(drm_core::File &file, std::span<char> arg) {
	auto args = loadArg<drm_virtgpu_3d_wait>(arg);

	auto bo = resolveBo(file, args.handle);
	if(!bo)
		co_return ENOENT;

	if(args.flags & VIRTGPU_WAIT_NOWAIT)
		co_return bo->isBusy() ? EBUSY : 0;

	co_await bo->waitIdle();
	co_return 0;
}
