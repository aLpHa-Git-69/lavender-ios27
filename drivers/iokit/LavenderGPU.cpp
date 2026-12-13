/*
 * LavenderGPU: the Adreno 512 for programs to use.
 *
 * lavender_gpu.c wakes the GPU and starts the command processor (the ladder up to step 12, boot-arg
 * lavgpu=30); when the ring is up it calls LavenderGPUStart() and this service appears. A program
 * opens it with IOServiceOpen() and speaks four requests (selectors of IOConnectCallStructMethod):
 *
 *   0 kLavInfo     -> struct lav_info: version, whether the GPU is ready, how many streams went in, last fence
 *   1 kLavBufNew   <- struct lav_buf_new {size}, -> {handle, address}: a buffer of physically contiguous memory,
 *                     zeroed, write-combined; address is what the GPU calls it (the GPU's translation of this
 *                     driver is the identity, so it is the physical address). The program maps it with
 *                     IOConnectMapMemory64(handle as the memory type).
 *   2 kLavBufFree  <- struct lav_buf_free {handle}
 *   3 kLavSubmit   <- an array of 32-bit PM4 words, -> struct lav_submit_out {fence, status}: the words go into the
 *                     ring followed by a cache flush and a fence write, and the call returns when the GPU has
 *                     reached the fence (it is synchronous: one stream at a time).
 *
 * Nothing here protects the system from a program that names addresses it does not own: this is the bring-up
 * interface (one trusted client, a root test tool or the Metal plug-in), not a security boundary.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <mach/vm_param.h>
#include <sys/systm.h>
#include "MiniIOSurface.h"

extern "C" {
int lavender_gpu_service_ready(void);
uint32_t lavender_gpu_service_submit(const uint32_t * dwords, uint32_t count, int * status);
uint32_t lavender_gpu_service_submit_ex(const uint32_t * dwords, uint32_t count, int * status, int nowait);
int lavender_gpu_service_wait(uint32_t seq);
void LavenderGPUStart(void);
void LavenderGPUSelfTest(void);
void flush_dcache64(addr64_t addr, unsigned count, int phys);
kern_return_t thread_terminate(thread_t thread);
}

enum {
	kLavInfo        = 0,
	kLavBufNew      = 1,
	kLavBufFree     = 2,
	kLavSubmit      = 3,
	kLavSubmitBuf   = 4,
	kLavMetal       = 5,
	kLavSurfaceInfo = 6,
	kLavSurfaceSync = 7,
	kLavWaitFence   = 8,
	kLavStats       = 9,
};

#define LAV_BUFFERS     2048
#define LAV_BUFFER_MAX  (32ull << 20)
#define LAV_SUBMIT_MAX  32768           /* bytes of PM4 words in one stream (8192 dwords) */

struct lav_info {
	uint32_t version, ready, submits, last_fence;
};
struct lav_buf_new {
	uint64_t size;
	uint32_t handle, pad;
	uint64_t address;
};
struct lav_buf_free {
	uint32_t handle, pad;
};
struct lav_submit_out {
	uint32_t fence, status;
};
struct lav_submit_buf {
	uint32_t handle, offset, dwords, pad;
};
struct lav_surface_info {
	uint32_t surface_id, pad;
	uint64_t address;
	uint32_t size, bytes_per_row;
};
struct lav_surface_sync {
	uint32_t surface_id, op;        /* 0 = clean (CPU->GPU), 1 = flush+inv (GPU->CPU) */
};

static IOLock * gLavLock;
static uint32_t gLavSubmits, gLavLast;
static uint32_t gLavVerbose;
static IOReturn lavMetalSet(uint32_t on);

/*
 * The pool: physically contiguous memory below 4 GB is nearly all gone a few minutes after boot (8 MB and 2 MB requests fail), and
 * the GPU needs buffers in one piece. So the service takes one big block while the system is still young (LavenderGPUStart) and
 * hands pieces of it out, a page at a time; when there is no pool a buffer is its own allocation, as before.
 */
#define LAV_POOL_PAGE   4096ull
#define LAV_MAX_POOLS   8
#define LAV_POOL_TARGET (224ull << 20)

struct lav_pool_chunk {
	IOBufferMemoryDescriptor * mem;
	uint64_t phys, size;
	uint8_t * used;
	uint32_t pages;
};

static struct lav_pool_chunk gPools[LAV_MAX_POOLS];
static uint32_t gPoolCount;

static void
lavPoolInit(void)
{
	static const uint64_t chunk_sizes[] = { 32ull << 20, 16ull << 20, 8ull << 20, 4ull << 20 };
	uint64_t total = 0;

	while (gPoolCount < LAV_MAX_POOLS && total < LAV_POOL_TARGET) {
		bool got = false;
		for (unsigned i = 0; i < sizeof(chunk_sizes) / sizeof(chunk_sizes[0]); i++) {
			uint64_t sz = chunk_sizes[i];
			if (total + sz > LAV_POOL_TARGET) {
				continue;
			}
			IOBufferMemoryDescriptor * m = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
			    kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMapWriteCombineCache, sz, 0x00000000FFFFF000ULL);
			if (m != NULL) {
				uint32_t pages = (uint32_t)(sz / LAV_POOL_PAGE);
				uint8_t * used = (uint8_t *)IOMallocData(pages);
				if (used == NULL) {
					m->release();
					continue;
				}
				bzero(used, pages);
				struct lav_pool_chunk * p = &gPools[gPoolCount++];
				p->mem = m;
				p->phys = m->getPhysicalSegment(0, NULL, kIOMemoryMapperNone);
				p->size = sz;
				p->used = used;
				p->pages = pages;
				total += sz;
				IOLog("LavenderGPU: pool[%u]: pa %llx size %llu MB (total %llu MB)\n",
				    gPoolCount - 1, p->phys, sz >> 20, total >> 20);
				got = true;
				break;
			}
		}
		if (!got) {
			break;
		}
	}
	if (gPoolCount == 0) {
		IOLog("LavenderGPU: no pool: buffers are allocated one by one\n");
	}
}

/* the first run of NPAGES free pages across all pool chunks (gLavLock held); returns chunk index & start page */
static bool
lavPoolTake(uint32_t npages, uint32_t * out_idx, uint32_t * out_at)
{
	for (uint32_t c = 0; c < gPoolCount; c++) {
		struct lav_pool_chunk * p = &gPools[c];
		uint32_t run = 0;

		if (p->pages < npages) {
			continue;
		}
		for (uint32_t i = 0; i < p->pages; i++) {
			run = p->used[i] ? 0 : run + 1;
			if (run == npages) {
				uint32_t at = i + 1 - npages;
				memset(p->used + at, 1, npages);
				*out_idx = c;
				*out_at = at;
				return true;
			}
		}
	}
	return false;
}

class LavenderGPU : public IOService
{
	OSDeclareDefaultStructors(LavenderGPU);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(LavenderGPU, IOService);

bool
LavenderGPU::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "LavenderGPUUserClient");
	setName("LavenderGPU");
	registerService();
	return true;
}

/*
 * Called from iokit_post_constructor_init, before any matching: the pool is taken while the low memory is still whole. By the time the
 * GPU's ring comes up (~110 s into boot) nothing bigger than 4 MB is left in one piece below 4 GB.
 */
static volatile uint32_t gPoolState;            /* 0 untried, 1 the early thread is on it, 2 it is finished */

static void
lavPoolThread(void * arg, wait_result_t wr)
{
	(void)arg;
	(void)wr;
	printf("LavenderGPU: early pool: thread start\n");
	lavPoolInit();
	printf("LavenderGPU: early pool: done, %u chunks\n", gPoolCount);
	gPoolState = 2;
	thread_terminate(current_thread());
}

extern "C" void
LavenderGPUPoolEarly(void)
{
	uint32_t v = 30;
	thread_t thread;

	(void)PE_parse_boot_argn("lavgpu", &v, sizeof(v));
	if (v == 0) {
		return;
	}
	if (gLavLock == NULL) {
		gLavLock = IOLockAlloc();
	}
	gPoolState = 1;
	if (kernel_thread_start(lavPoolThread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		gPoolState = 0;
	}
}

void
LavenderGPUStart(void)
{
	IOService * provider = IOService::getPlatform();
	LavenderGPU * gpu;

	if (gLavLock == NULL) {
		gLavLock = IOLockAlloc();
	}
	(void)PE_parse_boot_argn("lavgpu_verbose", &gLavVerbose, sizeof(gLavVerbose));
	for (int w = 0; gPoolState == 1 && w < 1200; w++) {   /* the early thread may still be looking: up to 2 minutes */
		IOSleep(100);
	}
	if (gPoolCount == 0 && gPoolState != 1) {
		lavPoolInit();
	}
	gpu = OSTypeAlloc(LavenderGPU);
	if (gpu == NULL || provider == NULL || !gpu->init() || !gpu->attach(provider)) {
		OSSafeReleaseNULL(gpu);
		IOLog("LavenderGPU: cannot create the service\n");
		return;
	}
	if (!gpu->start(provider)) {
		gpu->detach(provider);
		IOLog("LavenderGPU: the service did not start\n");
	} else {
		uint32_t lavmetal = 1, metal = 0;

		IOLog("LavenderGPU: service started\n");
		(void)PE_parse_boot_argn("lavmetal", &lavmetal, sizeof(lavmetal));
		(void)PE_parse_boot_argn("metal", &metal, sizeof(metal));
		if (lavmetal != 0 || metal != 0) {
			(void)lavMetalSet(1);
		}
	}
	gpu->release();
}

/*
 * Metal finds its device through the IOKit service of class IOAcceleratorES (the empty one the framebuffer driver publishes):
 * it reads MetalPluginName and MetalPluginClassName from it and loads /System/Library/Extensions/<name>.bundle. The properties
 * are put there only when a client asks (and taken away again), so the rest of the system keeps drawing as it did.
 */
static IOReturn
lavMetalSet(uint32_t on)
{
	OSDictionary * match = IOService::serviceMatching("IOAcceleratorES");
	IOService * accel = match != NULL ? IOService::copyMatchingService(match) : NULL;

	if (match != NULL) {
		match->release();
	}
	if (accel == NULL) {
		IOLog("LavenderGPU: Metal: there is no IOAcceleratorES service\n");
		return kIOReturnNotFound;
	}
	if (on) {
		accel->setProperty("MetalPluginName", "LavenderMetal");
		accel->setProperty("MetalPluginClassName", "LavenderMetalDevice");
	} else {
		accel->removeProperty("MetalPluginName");
		accel->removeProperty("MetalPluginClassName");
	}
	IOLog("LavenderGPU: Metal: plug-in properties %s on IOAcceleratorES\n", on ? "set" : "removed");
	accel->release();
	return kIOReturnSuccess;
}

struct lav_buf_slot {
	IOMemoryDescriptor * memory;
	uint64_t address;
	uint32_t poolIdx;
	uint32_t poolAt;
	uint32_t poolN;
};

class LavenderGPUUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(LavenderGPUUserClient);

	task_t                          fTask;
	struct lav_buf_slot *           fSlots;                 /* LAV_BUFFERS entries, dynamically allocated */

	IOReturn bufferNew(struct lav_buf_new * request);
	IOReturn bufferFree(uint32_t handle);
	IOReturn submit(IOExternalMethodArguments * args, struct lav_submit_out * out);
	IOReturn submitBuf(const struct lav_submit_buf * request, struct lav_submit_out * out);
	IOReturn run(uint32_t * words, size_t size, struct lav_submit_out * out, bool nowait = false);
	IOReturn surfaceInfo(struct lav_surface_info * request);
	IOReturn surfaceSync(const struct lav_surface_sync * request);

public:
	bool selfTest(void);
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(LavenderGPUUserClient, IOUserClient);

bool
LavenderGPUUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	fSlots = (struct lav_buf_slot *)IOMallocData(sizeof(struct lav_buf_slot) * LAV_BUFFERS);
	if (fSlots == NULL) {
		return false;
	}
	bzero(fSlots, sizeof(struct lav_buf_slot) * LAV_BUFFERS);
	return true;
}

void
LavenderGPUUserClient::free(void)
{
	if (fSlots != NULL) {
		IOLockLock(gLavLock);
		for (uint32_t i = 0; i < LAV_BUFFERS; i++) {
			if (fSlots[i].memory != NULL) {
				fSlots[i].memory->release();
				fSlots[i].memory = NULL;
				if (fSlots[i].poolN != 0 && fSlots[i].poolIdx < gPoolCount) {
					bzero(gPools[fSlots[i].poolIdx].used + fSlots[i].poolAt, fSlots[i].poolN);
					fSlots[i].poolN = 0;
				}
			}
		}
		IOLockUnlock(gLavLock);
		IOFreeData(fSlots, sizeof(struct lav_buf_slot) * LAV_BUFFERS);
		fSlots = NULL;
	}
	IOUserClient::free();
}

IOReturn
LavenderGPUUserClient::clientClose(void)
{
	if (fSlots != NULL) {
		IOLockLock(gLavLock);
		for (uint32_t i = 0; i < LAV_BUFFERS; i++) {
			if (fSlots[i].memory != NULL) {
				fSlots[i].memory->release();
				fSlots[i].memory = NULL;
				if (fSlots[i].poolN != 0 && fSlots[i].poolIdx < gPoolCount) {
					bzero(gPools[fSlots[i].poolIdx].used + fSlots[i].poolAt, fSlots[i].poolN);
					fSlots[i].poolN = 0;
				}
			}
		}
		IOLockUnlock(gLavLock);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

IOReturn
LavenderGPUUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	IOReturn ret = kIOReturnBadArgument;

	if (fSlots == NULL) {
		return kIOReturnNoMemory;
	}
	IOLockLock(gLavLock);
	if (type >= 1 && type <= LAV_BUFFERS && fSlots[type - 1].memory != NULL) {
		fSlots[type - 1].memory->retain();
		*memory = fSlots[type - 1].memory;
		*options = fSlots[type - 1].poolN != 0 ? kIOMapWriteCombineCache : 0;
		if (gLavVerbose) {
			IOLog("LavenderGPU: map of buffer %u (%s)\n", (unsigned)type, fSlots[type - 1].poolN != 0 ? "pool" : "own");
		}
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gLavLock);
	return ret;
}

IOReturn
LavenderGPUUserClient::bufferNew(struct lav_buf_new * request)
{
	IOMemoryDescriptor * memory = NULL;
	uint64_t size = round_page_64(request->size);
	uint32_t slot = LAV_BUFFERS;
	uint32_t pidx = 0, at = 0, npages = 0;

	if (fSlots == NULL || request->size == 0 || size > LAV_BUFFER_MAX) {
		return kIOReturnBadArgument;
	}
	if (gPoolCount != 0) {
		uint32_t need = (uint32_t)(size / LAV_POOL_PAGE);
		bool got;

		IOLockLock(gLavLock);
		got = lavPoolTake(need, &pidx, &at);
		IOLockUnlock(gLavLock);
		if (got) {
			npages = need;
			struct lav_pool_chunk * p = &gPools[pidx];
			memory = IOSubMemoryDescriptor::withSubRange(p->mem, (uint64_t)at * LAV_POOL_PAGE, size, kIODirectionInOut);
			if (memory == NULL) {
				IOLockLock(gLavLock);
				bzero(p->used + at, npages);
				IOLockUnlock(gLavLock);
				npages = 0;
			} else {
				bzero((uint8_t *)p->mem->getBytesNoCopy() + (uint64_t)at * LAV_POOL_PAGE, size);
			}
		}
	}
	if (memory == NULL && (gPoolCount == 0 || size <= (1ull << 20))) {
		npages = 0;
		memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMapWriteCombineCache,
		    size, 0x00000000FFFFF000ULL);
	}
	if (memory == NULL) {
		IOLog("LavenderGPU: no contiguous memory for a buffer of %llu bytes\n", size);
		return kIOReturnNoMemory;
	}
	IOLockLock(gLavLock);
	for (uint32_t i = 0; i < LAV_BUFFERS; i++) {
		if (fSlots[i].memory == NULL) {
			slot = i;
			break;
		}
	}
	if (slot == LAV_BUFFERS) {
		if (npages != 0) {
			bzero(gPools[pidx].used + at, npages);
		}
		IOLockUnlock(gLavLock);
		memory->release();
		return kIOReturnNoResources;
	}
	fSlots[slot].memory = memory;
	fSlots[slot].poolIdx = pidx;
	fSlots[slot].poolAt = at;
	fSlots[slot].poolN = npages;
	fSlots[slot].address = npages != 0 ? gPools[pidx].phys + (uint64_t)at * LAV_POOL_PAGE :
	    memory->getPhysicalSegment(0, NULL, kIOMemoryMapperNone);
	request->handle = slot + 1;
	request->address = fSlots[slot].address;
	request->size = size;
	IOLockUnlock(gLavLock);
	if (gLavVerbose) {
		IOLog("LavenderGPU: buffer %u: pa %llx size %llu%s\n", request->handle, request->address, size, npages != 0 ? " (pool)" : "");
	}
	return kIOReturnSuccess;
}

IOReturn
LavenderGPUUserClient::bufferFree(uint32_t handle)
{
	IOReturn ret = kIOReturnBadArgument;

	if (fSlots == NULL) {
		return kIOReturnNoMemory;
	}
	IOLockLock(gLavLock);
	if (handle >= 1 && handle <= LAV_BUFFERS && fSlots[handle - 1].memory != NULL) {
		fSlots[handle - 1].memory->release();
		fSlots[handle - 1].memory = NULL;
		if (fSlots[handle - 1].poolN != 0 && fSlots[handle - 1].poolIdx < gPoolCount) {
			bzero(gPools[fSlots[handle - 1].poolIdx].used + fSlots[handle - 1].poolAt, fSlots[handle - 1].poolN);
			fSlots[handle - 1].poolN = 0;
		}
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gLavLock);
	return ret;
}

/* The stream comes inline (up to 4 KB) or as a memory descriptor (larger); either way it is copied before use. */
IOReturn
LavenderGPUUserClient::submit(IOExternalMethodArguments * args, struct lav_submit_out * out)
{
	uint32_t * words;
	size_t size;

	if (args->structureInputDescriptor != NULL) {
		size = (size_t)args->structureInputDescriptor->getLength();
	} else {
		size = args->structureInputSize;
	}
	if (size == 0 || size > LAV_SUBMIT_MAX || (size & 3) != 0) {
		return kIOReturnBadArgument;
	}
	words = (uint32_t *)IOMallocData(size);
	if (words == NULL) {
		return kIOReturnNoMemory;
	}
	if (args->structureInputDescriptor != NULL) {
		if (args->structureInputDescriptor->readBytes(0, words, size) != size) {
			IOFreeData(words, size);
			return kIOReturnVMError;
		}
	} else {
		memcpy(words, args->structureInput, size);
	}
	return run(words, size, out, false);
}

IOReturn
LavenderGPUUserClient::run(uint32_t * words, size_t size, struct lav_submit_out * out, bool nowait)
{
	IOReturn ret = kIOReturnSuccess;
	int status = 0;

	IOLockLock(gLavLock);
	out->fence = lavender_gpu_service_submit_ex(words, (uint32_t)(size / 4), &status, nowait ? 1 : 0);
	if (out->fence != 0) {
		gLavSubmits++;
		gLavLast = out->fence;
	}
	IOLockUnlock(gLavLock);
	if (status != 0 || gLavVerbose || gLavSubmits <= 5) {
		IOLog("LavenderGPU: submit of %llu bytes: fence %u status %d, first words %08x %08x %08x %08x\n", (unsigned long long)size, out->fence, status, size >= 4 ? words[0] : 0, size >= 8 ? words[1] : 0, size >= 12 ? words[2] : 0, size >= 16 ? words[3] : 0);
	}
	out->status = (uint32_t)status;
	if (status != 0) {
		ret = kIOReturnIOError;
	}
	IOFreeData(words, size);
	return ret;
}

/* The stream is already in one of the client's buffers: copy it out of there, which avoids IOKit's large-input path. */
IOReturn
LavenderGPUUserClient::submitBuf(const struct lav_submit_buf * request, struct lav_submit_out * out)
{
	uint32_t * words;
	size_t size = (size_t)request->dwords * 4;
	IOReturn ret = kIOReturnBadArgument;

	if (request->dwords == 0 || size > LAV_SUBMIT_MAX || (request->offset & 3) != 0) {
		return kIOReturnBadArgument;
	}
	words = (uint32_t *)IOMallocData(size);
	if (words == NULL) {
		return kIOReturnNoMemory;
	}
	IOLockLock(gLavLock);
	if (fSlots != NULL && request->handle >= 1 && request->handle <= LAV_BUFFERS &&
	    fSlots[request->handle - 1].memory != NULL &&
	    (uint64_t)request->offset + size <= fSlots[request->handle - 1].memory->getLength()) {
		if (fSlots[request->handle - 1].memory->readBytes(request->offset, words, size) == size) {
			ret = kIOReturnSuccess;
		} else {
			ret = kIOReturnVMError;
		}
	}
	IOLockUnlock(gLavLock);
	if (ret != kIOReturnSuccess) {
		IOFreeData(words, size);
		return ret;
	}
	return run(words, size, out, (request->pad & 1u) != 0);
}

IOReturn
LavenderGPUUserClient::surfaceInfo(struct lav_surface_info * request)
{
	request->address = 0;
	request->size = 0;
	request->bytes_per_row = 0;
	MiniIOSurface * s = MiniIOSurfaceCopy(request->surface_id);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	uint64_t pa = MiniIOSurfaceScanoutAddress(s);
	if (pa != 0 && s->info.allocSize != 0 &&
	    pa + s->info.allocSize <= 0x100000000ULL &&
	    (s->info.bytesPerRow & 63u) == 0 && (pa & 63u) == 0) {
		request->address = pa;
		request->size = s->info.allocSize;
		request->bytes_per_row = s->info.bytesPerRow;
	}
	MiniIOSurfaceDrop(s);
	return kIOReturnSuccess;
}

IOReturn
LavenderGPUUserClient::surfaceSync(const struct lav_surface_sync * request)
{
	MiniIOSurface * s = MiniIOSurfaceCopy(request->surface_id);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	uint8_t * va = s->pixels();
	if (va != NULL && s->info.allocSize != 0) {
		flush_dcache64((addr64_t)(uintptr_t)va, s->info.allocSize, 0);
	}
	MiniIOSurfaceDrop(s);
	return kIOReturnSuccess;
}

IOReturn
LavenderGPUUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	union {
		struct lav_info info;
		struct lav_buf_new bufNew;
		struct lav_buf_free bufFree;
		struct lav_submit_out out;
		struct lav_surface_info surfInfo;
		struct lav_surface_sync surfSync;
	} r;
	size_t size = args->structureInputSize;
	IOReturn ret = kIOReturnSuccess;
	size_t outSize = 0;

	bzero(&r, sizeof(r));
	switch (selector) {
	case kLavInfo:
		r.info.version = 2; /* async streams inside commit; sync at commit end so scanout never tears */
		r.info.ready = lavender_gpu_service_ready() ? 1 : 0;
		r.info.submits = gLavSubmits;
		r.info.last_fence = gLavLast;
		outSize = sizeof(r.info);
		break;
	case kLavBufNew:
		if (args->structureInput == NULL || size < sizeof(uint64_t)) {
			return kIOReturnBadArgument;
		}
		memcpy(&r.bufNew, args->structureInput, size < sizeof(r.bufNew) ? size : sizeof(r.bufNew));
		ret = bufferNew(&r.bufNew);
		outSize = sizeof(r.bufNew);
		break;
	case kLavBufFree:
		if (args->structureInput == NULL || size < sizeof(uint32_t)) {
			return kIOReturnBadArgument;
		}
		memcpy(&r.bufFree, args->structureInput, size < sizeof(r.bufFree) ? size : sizeof(r.bufFree));
		ret = bufferFree(r.bufFree.handle);
		break;
	case kLavSubmit:
		if (!lavender_gpu_service_ready()) {
			return kIOReturnNotReady;
		}
		ret = submit(args, &r.out);
		outSize = sizeof(r.out);
		break;
	case kLavSubmitBuf:
		if (args->structureInput == NULL || size < sizeof(struct lav_submit_buf)) {
			return kIOReturnBadArgument;
		}
		if (!lavender_gpu_service_ready()) {
			return kIOReturnNotReady;
		}
		ret = submitBuf((const struct lav_submit_buf *)args->structureInput, &r.out);
		outSize = sizeof(r.out);
		break;
	case kLavMetal:
		if (args->structureInput == NULL || size < sizeof(uint32_t)) {
			return kIOReturnBadArgument;
		}
		ret = lavMetalSet(*(const uint32_t *)args->structureInput);
		break;
	case kLavSurfaceInfo:
		if (args->structureInput == NULL || size < sizeof(uint32_t)) {
			return kIOReturnBadArgument;
		}
		memcpy(&r.surfInfo, args->structureInput, size < sizeof(r.surfInfo) ? size : sizeof(r.surfInfo));
		ret = surfaceInfo(&r.surfInfo);
		outSize = sizeof(r.surfInfo);
		break;
	case kLavSurfaceSync:
		if (args->structureInput == NULL || size < sizeof(struct lav_surface_sync)) {
			return kIOReturnBadArgument;
		}
		memcpy(&r.surfSync, args->structureInput, sizeof(r.surfSync));
		ret = surfaceSync(&r.surfSync);
		break;
	case kLavWaitFence:
		if (args->structureInput == NULL || size < sizeof(uint32_t)) {
			return kIOReturnBadArgument;
		}
		if (!lavender_gpu_service_ready()) {
			return kIOReturnNotReady;
		}
		{
			uint32_t seq = 0;
			memcpy(&seq, args->structureInput, sizeof(seq));
			int werr = lavender_gpu_service_wait(seq);
			ret = werr == 0 ? kIOReturnSuccess : kIOReturnTimeout;
		}
		break;
	case kLavStats:
		ret = kIOReturnSuccess;
		break;
	default:
		IOLog("LavenderGPU: request %u is not known here\n", selector);
		return kIOReturnUnsupported;
	}
	if (args->structureOutput != NULL && outSize != 0) {
		if (args->structureOutputSize > outSize) {
			args->structureOutputSize = (uint32_t)outSize;
		}
		memcpy(args->structureOutput, &r, args->structureOutputSize);
	}
	return ret;
}

/* PM4 type 7 header: odd parity of the count and of the opcode, as the CP wants it. */
static uint32_t
lav_parity(uint32_t v)
{
	v ^= v >> 16;
	v ^= v >> 8;
	v ^= v >> 4;
	return (0x9669u >> (v & 0xf)) & 1u;
}

static uint32_t
lav_pkt7(uint32_t opcode, uint32_t count)
{
	return 0x70000000u | (count & 0x3fff) | (lav_parity(count) << 15) | ((opcode & 0x7f) << 16) | (lav_parity(opcode) << 23);
}

/*
 * What a program would do, from inside the kernel: open (initWithTask), ask for the state, make a buffer, have the
 * GPU write two words into it with CP_MEM_WRITE through a submitted stream, read them back, give the buffer back.
 */
bool
LavenderGPUUserClient::selfTest(void)
{
	IOExternalMethodArguments args;
	struct lav_info info;
	struct lav_buf_new bn;
	struct lav_buf_free bf;
	struct lav_submit_out out;
	uint32_t stream[8];
	volatile uint32_t * words;
	IOReturn ret;
	bool ok = false;

	bzero(&args, sizeof(args));
	bzero(&info, sizeof(info));
	args.structureOutput = &info;
	args.structureOutputSize = sizeof(info);
	ret = externalMethod(kLavInfo, &args, NULL, NULL, NULL);
	IOLog("LavenderGPU: selftest info: ret %x version %u ready %u submits %u last %u\n", ret, info.version, info.ready, info.submits, info.last_fence);

	bzero(&bn, sizeof(bn));
	bn.size = 4096;
	bzero(&args, sizeof(args));
	args.structureInput = &bn;
	args.structureInputSize = sizeof(bn);
	args.structureOutput = &bn;
	args.structureOutputSize = sizeof(bn);
	ret = externalMethod(kLavBufNew, &args, NULL, NULL, NULL);
	IOLog("LavenderGPU: selftest buffer: ret %x handle %u address %llx size %llu\n", ret, bn.handle, bn.address, bn.size);
	if (ret != kIOReturnSuccess || bn.handle == 0) {
		return false;
	}
	words = fSlots[bn.handle - 1].poolN != 0 ?
	    (volatile uint32_t *)((uint8_t *)gPools[fSlots[bn.handle - 1].poolIdx].mem->getBytesNoCopy() +
	    (uint64_t)fSlots[bn.handle - 1].poolAt * LAV_POOL_PAGE) :
	    (volatile uint32_t *)((IOBufferMemoryDescriptor *)fSlots[bn.handle - 1].memory)->getBytesNoCopy();

	stream[0] = lav_pkt7(61, 3);                    /* CP_MEM_WRITE: address, then the words */
	stream[1] = (uint32_t)bn.address;
	stream[2] = (uint32_t)(bn.address >> 32);
	stream[3] = 0x5eed1234u;
	stream[4] = lav_pkt7(61, 3);
	stream[5] = (uint32_t)(bn.address + 4);
	stream[6] = (uint32_t)((bn.address + 4) >> 32);
	stream[7] = 0x600dcafeu;
	bzero(&args, sizeof(args));
	bzero(&out, sizeof(out));
	args.structureInput = stream;
	args.structureInputSize = sizeof(stream);
	args.structureOutput = &out;
	args.structureOutputSize = sizeof(out);
	ret = externalMethod(kLavSubmit, &args, NULL, NULL, NULL);
	IOLog("LavenderGPU: selftest submit: ret %x fence %u status %u, buffer words %08x %08x (want 5eed1234 600dcafe)\n",
	    ret, out.fence, out.status, words[0], words[1]);
	ok = ret == kIOReturnSuccess && words[0] == 0x5eed1234u && words[1] == 0x600dcafeu;

	bzero(&bf, sizeof(bf));
	bf.handle = bn.handle;
	bzero(&args, sizeof(args));
	args.structureInput = &bf;
	args.structureInputSize = sizeof(bf);
	ret = externalMethod(kLavBufFree, &args, NULL, NULL, NULL);
	IOLog("LavenderGPU: selftest free: ret %x; %s\n", ret, ok ? "PASSED" : "FAILED");
	return ok;
}

void
LavenderGPUSelfTest(void)
{
	LavenderGPUUserClient * client = OSTypeAlloc(LavenderGPUUserClient);

	if (client == NULL || !client->init() || !client->initWithTask(kernel_task, NULL, 0, NULL)) {
		IOLog("LavenderGPU: selftest: no client\n");
		OSSafeReleaseNULL(client);
		return;
	}
	client->selfTest();
	client->clientClose();
	client->release();
}
