/* LavenderRender.inc: M5.4 - textures, render pipeline states and the render encoder. Included by LavenderMetal.m (one
 * translation unit), after the compute classes and before the device. One draw is one stream (lava5r.c), sysmem mode; the
 * colour target is a texture the encoder cleared (by the CPU) or loaded. No depth, blending or sampling yet; what is not
 * served is refused by name in the log. */

typedef struct { double x, y, w, h, znear, zfar; } LavViewport;
typedef struct { uint64_t x, y, w, h; } LavScissor;
typedef struct { LavOrigin origin; LavSize size; } LavRegion;
typedef struct { double r, g, b, a; } LavClear;

static id
msg0(id o, const char * sel)
{
	return o != nil ? ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel)) : nil;
}

static uint64_t
msgU(id o, const char * sel)
{
	return o != nil ? ((uint64_t (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel)) : 0;
}

static id
msgAt(id o, const char * sel, uint64_t i)
{
	return o != nil ? ((id (*)(id, SEL, uint64_t))objc_msgSend)(o, sel_registerName(sel), i) : nil;
}

#define PF_A8         1
#define PF_R8         10
#define PF_R16_UNORM  20
#define PF_R16        23
#define PF_R16F       25
#define PF_RG8        30
#define PF_B5G6R5     40
#define PF_BGR5A1     43
#define PF_R32_UINT   53
#define PF_R32F       55
#define PF_RG16_UNORM 60
#define PF_RG16F      65
#define PF_RGBA8      70
#define PF_RGBA8_SRGB 71
#define PF_BGRA8      80
#define PF_BGRA8_SRGB 81
#define PF_RGB10A2    90
#define PF_BGR10A2    94
#define PF_RG32F      105
#define PF_RGBA16F    115
#define PF_D16_UNORM  250
#define PF_D32F       252
#define PF_STENCIL8   253
#define PF_D24_S8     255
#define PF_D32F_S8    260

static uint32_t
lavFmtFromMetal(uint32_t mtlFmt, uint32_t * bpp)
{
	switch (mtlFmt) {
	case PF_A8:         if (bpp) *bpp = 1; return LAV5_FMT_A8;
	case PF_R8:         if (bpp) *bpp = 1; return LAV5_FMT_R8;
	case PF_R16_UNORM:  if (bpp) *bpp = 2; return LAV5_FMT_R16;
	case PF_R16:        if (bpp) *bpp = 2; return LAV5_FMT_R16;
	case PF_R16F:       if (bpp) *bpp = 2; return LAV5_FMT_R16F;
	case PF_RG8:        if (bpp) *bpp = 2; return LAV5_FMT_RG8;
	case PF_B5G6R5:     if (bpp) *bpp = 2; return LAV5_FMT_B5G6R5;
	case PF_BGR5A1:     if (bpp) *bpp = 2; return LAV5_FMT_BGR5A1;
	case PF_R32_UINT:   if (bpp) *bpp = 4; return LAV5_FMT_R32_UINT;
	case PF_R32F:       if (bpp) *bpp = 4; return LAV5_FMT_R32F;
	case PF_RG16_UNORM: if (bpp) *bpp = 4; return LAV5_FMT_RG16_UNORM;
	case PF_RG16F:      if (bpp) *bpp = 4; return LAV5_FMT_RG16F;
	case PF_RGBA8:      if (bpp) *bpp = 4; return LAV5_FMT_RGBA8;
	case PF_RGBA8_SRGB: if (bpp) *bpp = 4; return LAV5_FMT_RGBA8_SRGB;
	case PF_BGRA8:      if (bpp) *bpp = 4; return LAV5_FMT_BGRA8;
	case PF_BGRA8_SRGB: if (bpp) *bpp = 4; return LAV5_FMT_BGRA8_SRGB;
	case PF_RGB10A2:    if (bpp) *bpp = 4; return LAV5_FMT_RGB10A2;
	case PF_BGR10A2:    if (bpp) *bpp = 4; return LAV5_FMT_BGR10A2;
	case PF_RG32F:      if (bpp) *bpp = 8; return LAV5_FMT_RG32F;
	case PF_RGBA16F:    if (bpp) *bpp = 8; return LAV5_FMT_RGBA16F;
	case PF_D16_UNORM:  if (bpp) *bpp = 2; return LAV5_FMT_D16;
	case PF_D32F:       if (bpp) *bpp = 4; return LAV5_FMT_D32F;
	case PF_D32F_S8:    if (bpp) *bpp = 4; return LAV5_FMT_D32F;
	case PF_D24_S8:     if (bpp) *bpp = 4; return LAV5_FMT_D24_S8;
	case PF_STENCIL8:   if (bpp) *bpp = 1; return LAV5_FMT_STENCIL8;
	default:            if (bpp) *bpp = 0; return 0xffu;
	}
}

static BOOL
mtlFmtIsDepthStencil(uint32_t mtlFmt)
{
	return mtlFmt == PF_D16_UNORM || mtlFmt == PF_D32F || mtlFmt == PF_D32F_S8 ||
	    mtlFmt == PF_D24_S8 || mtlFmt == PF_STENCIL8;
}

static uint32_t
a5xxDepthFmtFromMetal(uint32_t mtlFmt)
{
	switch (mtlFmt) {
	case PF_D16_UNORM: return 1u;   /* DEPTH5_16 */
	case PF_D24_S8:    return 2u;   /* DEPTH5_24_8 */
	case PF_D32F:
	case PF_D32F_S8:   return 4u;   /* DEPTH5_32 */
	default:           return 0u;   /* DEPTH5_NONE */
	}
}

struct texstate {
	IOSurfaceRef surface;                   /* retained: the texture is backed by an IOSurface; sync on read/present */
	id backingBuffer;                       /* retained: buffer-backed linear texture (newTextureWithDescriptor:offset:bytesPerRow:) */
	id parentTex;                           /* retained: parent texture when created via newTextureViewWithPixelFormat: */
	uint64_t backingOffset, backingPitch;
	BOOL backingAlias;
	BOOL zeroCopy;                          /* YES: GPU renders directly to contiguous scanout IOSurface (no surfaceCopy) */
	uint32_t surfaceId;
	struct lbuf b;
	uint32_t width, height, format, pitch;
	uint32_t mips, bpp, texType, lastSeed;
	BOOL seedValid;
	uint64_t usage, storage;
	id label;
};

static id
deviceNewTexture(__unused id self, __unused SEL _cmd, id desc)
{
	uint64_t w = msgU(desc, "width"), h = msgU(desc, "height"), fmt = msgU(desc, "pixelFormat"), type = msgU(desc, "textureType");
	uint64_t depth = msgU(desc, "depth"), mips = msgU(desc, "mipmapLevelCount"), samples = msgU(desc, "sampleCount");
	uint64_t layers = msgU(desc, "arrayLength");
	struct texstate * st;
	id o;
	size_t pitch, len;
	uint32_t bpp = 0;
	BOOL ok;

	if (type == 0 && h == 0) {
		h = 1;
	}
	if (type == 7 && depth == 1) {
		type = 2;
	}
	if (!lavOpen() || w == 0 || h == 0 || w > 4096 || h > 4096) {
		lavlog("newTexture %llux%llu refused", (unsigned long long)w, (unsigned long long)h);
		return nil;
	}
	if (lavFmtFromMetal((uint32_t)fmt, &bpp) == 0xffu || (type != 2 && type != 0) || depth > 1 || samples > 1 || layers > 1) {
		static uint32_t rejectLog;
		if (rejectLog < 8) {
			lavlog("newTexture %llux%llux%llu: pixel format %llu, type %llu, %llu mips, %llu samples, %llu layers: not served",
			    (unsigned long long)w, (unsigned long long)h, (unsigned long long)depth,
			    (unsigned long long)fmt, (unsigned long long)type, (unsigned long long)mips, (unsigned long long)samples,
			    (unsigned long long)layers);
			rejectLog++;
		}
		return nil;
	}
	pitch = ((size_t)w * bpp + 63) & ~(size_t)63;
	len = pitch * (size_t)h;
	if (mips > 1) {
		size_t mw = (size_t)w, mh = (size_t)h;
		for (uint64_t l = 1; l < mips && l < 16; l++) {
			mw = mw > 1 ? mw >> 1 : 1;
			mh = mh > 1 ? mh >> 1 : 1;
			len += ((mw * bpp + 63u) & ~(size_t)63u) * mh;
		}
	}
	if (len > (16u << 20)) {
		lavlog("newTexture %llux%llu fmt %llu len %zu > 16MB refused", (unsigned long long)w, (unsigned long long)h,
		    (unsigned long long)fmt, len);
		return nil;
	}
	o = makeObject(gTextureClass, sizeof(struct texstate));
	if (o == nil) {
		return nil;
	}
	st = STATE(o, struct texstate);
	memset(st, 0, sizeof(*st));
	pthread_mutex_lock(&gGPULock);
	ok = lavBufNewTex((len + 4095) & ~(size_t)4095, &st->b);   /* x00qd: not zeroed (undefined in Metal), may be reused */
	if (ok) {
		gLavStat[0]++;
		if (st->b.slab < 0) {
			gLavStat[2]++;
		}
	} else {
		gLavStat[10]++;
	}
	lavStatSend();
	pthread_mutex_unlock(&gGPULock);
	if (!ok) {
		[o release];
		return nil;
	}
	st->width = (uint32_t)w;
	st->height = (uint32_t)h;
	st->format = (uint32_t)fmt;
	st->pitch = (uint32_t)pitch;
	st->mips = mips > 0 ? (uint32_t)mips : 1u;
	st->bpp = bpp;
	st->texType = (uint32_t)type;
	st->usage = msgU(desc, "usage");
	st->storage = msgU(desc, "storageMode");
	lavdbg("texture %llux%llu format %llu, pitch %zu, at GPU %#llx", (unsigned long long)w, (unsigned long long)h,
	    (unsigned long long)fmt, pitch, (unsigned long long)st->b.gpu);
	return o;
}

/* Fast 128-byte NEON streaming copy with non-temporal stores for reading Write-Combine GPU memory on arm64. */
static void
copyRowFast(uint8_t * dst, const uint8_t * src, size_t n)
{
#if defined(__aarch64__)
	uint8_t * d = dst;
	const uint8_t * s = src;
	size_t c128 = n >> 7;
	if (c128 != 0) {
		__asm__ volatile(
		    "1:\n"
		    "ldp q0, q1, [%[s]], #32\n"
		    "ldp q2, q3, [%[s]], #32\n"
		    "ldp q4, q5, [%[s]], #32\n"
		    "ldp q6, q7, [%[s]], #32\n"
		    "stnp q0, q1, [%[d]]\n"
		    "stnp q2, q3, [%[d], #32]\n"
		    "stnp q4, q5, [%[d], #64]\n"
		    "stnp q6, q7, [%[d], #96]\n"
		    "add %[d], %[d], #128\n"
		    "subs %[c], %[c], #1\n"
		    "b.ne 1b\n"
		    : [d] "+r"(d), [s] "+r"(s), [c] "+r"(c128)
		    :
		    : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "cc", "memory");
		n &= 127u;
	}
	if (n >= 64) {
		__asm__ volatile(
		    "ldp q0, q1, [%[s]], #32\n"
		    "ldp q2, q3, [%[s]], #32\n"
		    "stnp q0, q1, [%[d]]\n"
		    "stnp q2, q3, [%[d], #32]\n"
		    "add %[d], %[d], #64\n"
		    : [d] "+r"(d), [s] "+r"(s)
		    :
		    : "v0", "v1", "v2", "v3", "memory");
		n -= 64;
	}
	if (n != 0) {
		memcpy(d, s, n);
	}
	return;
#else
	memcpy(dst, src, n);
#endif
}

/* IOSurface <-> the texture's own memory (the GPU cannot reach an IOSurface's scattered pages): parallel 4-core NEON copy */
static void
surfaceCopy(struct texstate * t, BOOL toSurface)
{
	size_t sp, rows = t->height, row = (size_t)t->width * t->bpp;
	uint8_t * base;
	uint8_t * gpuCpu = (uint8_t *)t->b.cpu;
	size_t pitch = t->pitch;

	if (IOSurfaceLock(t->surface, toSurface ? 0 : kIOSurfaceLockReadOnly, NULL) != 0) {
		lavlog("IOSurfaceLock failed");
		return;
	}
	sp = IOSurfaceGetBytesPerRow(t->surface);
	base = IOSurfaceGetBaseAddress(t->surface);
	if (IOSurfaceGetHeight(t->surface) < rows) {
		rows = IOSurfaceGetHeight(t->surface);
	}
	if (sp < row) {
		row = sp;
	}
	if (rows >= 64 && rows * row >= 131072) {
		const size_t nthr = 4;
		dispatch_apply(nthr, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^(size_t band) {
			size_t y0 = (rows * band) / nthr;
			size_t y1 = (rows * (band + 1)) / nthr;
			if (toSurface) {
				if (sp == pitch && row == sp) {
					copyRowFast(base + y0 * sp, gpuCpu + y0 * pitch, (y1 - y0) * row);
				} else {
					for (size_t y = y0; y < y1; y++) {
						copyRowFast(base + y * sp, gpuCpu + y * pitch, row);
					}
				}
			} else {
				if (sp == pitch && row == sp) {
					memcpy(gpuCpu + y0 * pitch, base + y0 * sp, (y1 - y0) * row);
				} else {
					for (size_t y = y0; y < y1; y++) {
						memcpy(gpuCpu + y * pitch, base + y * sp, row);
					}
				}
			}
		});
	} else {
		for (size_t y = 0; y < rows; y++) {
			if (toSurface) {
				copyRowFast(base + y * sp, gpuCpu + y * pitch, row);
			} else {
				memcpy(gpuCpu + y * pitch, base + y * sp, row);
			}
		}
	}
	IOSurfaceUnlock(t->surface, toSurface ? 0 : kIOSurfaceLockReadOnly, NULL);
	t->lastSeed = IOSurfaceGetSeed(t->surface);
	t->seedValid = YES;
}

/* Pull IOSurface or unaligned backing buffer bytes into GPU memory when modified externally. */
static void
surfacePullIfDirty(struct texstate * t)
{
	if (t->parentTex != nil) {
		surfacePullIfDirty(STATE(t->parentTex, struct texstate));
		return;
	}
	if (t->backingBuffer != nil && !t->backingAlias) {
		struct bufstate * bs = STATE(t->backingBuffer, struct bufstate);
		size_t row = (size_t)t->width * t->bpp;

		lavWaitAll(3);                  /* x00qd: a stream in flight may read the texture */
		if (t->backingPitch < row) {
			row = (size_t)t->backingPitch;
		}
		for (uint32_t y = 0; y < t->height; y++) {
			memcpy((uint8_t *)t->b.cpu + (size_t)y * t->pitch,
			    (const uint8_t *)bs->b.cpu + t->backingOffset + (size_t)y * t->backingPitch, row);
		}
		return;
	}
	if (t->surface == NULL) {
		return;
	}
	if (t->zeroCopy) {
		if (!t->seedValid || IOSurfaceGetSeed(t->surface) != t->lastSeed) {
			lavWaitAll(3);
			lavSurfaceSync(t->surfaceId, 1);
			t->lastSeed = IOSurfaceGetSeed(t->surface);
			t->seedValid = YES;
		}
		return;
	}
	if (!t->seedValid || IOSurfaceGetSeed(t->surface) != t->lastSeed) {
		lavWaitAll(3);
		surfaceCopy(t, NO);
	}
}

static void
cbSyncSurfaces(struct cbstate * st)
{
	static uint32_t syncLog;
	id synced[32];
	size_t nsynced = 0;

	for (size_t i = 0; i < st->nops; i++) {
		id cand[8] = { nil };
		size_t ncand = 0;

		if (st->ops[i].kind == OP_DRAW && st->ops[i].draw != NULL) {
			cand[ncand++] = st->ops[i].draw->target;
			for (int j = 1; j < 8; j++) {
				if (st->ops[i].draw->xtarget[j] != nil) {
					cand[ncand++] = st->ops[i].draw->xtarget[j];
				}
			}
		} else if (st->ops[i].kind == OP_CLEAR) {
			cand[ncand++] = st->ops[i].dst;
		} else if (st->ops[i].kind == OP_COPY_TEX && st->ops[i].copytex != NULL) {
			cand[ncand++] = st->ops[i].copytex->dst;
		}
		for (size_t c = 0; c < ncand; c++) {
			id tex = cand[c];
			BOOL seen = NO;
			struct texstate * ts;

			if (tex == nil || STATE(tex, struct texstate)->surface == NULL) {
				continue;
			}
			for (size_t s = 0; s < nsynced; s++) {
				if (synced[s] == tex) {
					seen = YES;
					break;
				}
			}
			if (seen) {
				continue;
			}
			if (nsynced < 32) {
				synced[nsynced++] = tex;
			}
			ts = STATE(tex, struct texstate);
			if (ts->zeroCopy) {
				/* SweetFramebuffer::directPresent() / texGetBytes() / runCopyTex() flush dcache right before any CPU read; skip duplicate 10 MB sync here. */
				ts->lastSeed = IOSurfaceGetSeed(ts->surface);
				ts->seedValid = YES;
				if (syncLog < 12) {
					lavlog("sync #%u %ux%u fmt %u (zero-copy id=%u)",
					    syncLog, ts->width, ts->height, ts->format, ts->surfaceId);
					syncLog++;
				}
				continue;
			}
			surfaceCopy(ts, YES);
			if (syncLog < 12 && ts->bpp == 4 && ts->width >= 2 && ts->height >= 2) {
				const uint8_t * p = (const uint8_t *)ts->b.cpu;
				uint32_t p0 = 0, pm = 0, pe = 0;

				memcpy(&p0, p, 4);
				memcpy(&pm, p + (size_t)(ts->height / 2) * ts->pitch + (size_t)(ts->width / 2) * 4, 4);
				memcpy(&pe, p + (size_t)(ts->height - 1) * ts->pitch + (size_t)(ts->width - 1) * 4, 4);
				lavlog("sync #%u %ux%u fmt %u px[tl,mid,br]: %08x %08x %08x",
				    syncLog, ts->width, ts->height, ts->format, p0, pm, pe);
				syncLog++;
			}
		}
	}
}

static id
deviceNewTextureSurface(id self, SEL cmd, id desc, IOSurfaceRef surface, uint64_t plane)
{
	static uint32_t zcLog;
	id o;
	struct texstate * st;
	uint32_t sfmt, sid, bpp = 0;
	uint64_t w, h, fmt, type, depth, mips, samples, layers;
	struct lav_surface_info zc;

	if (surface == NULL || plane != 0) {
		lavlog("newTexture from an IOSurface: plane %llu refused", (unsigned long long)plane);
		return nil;
	}
	sfmt = IOSurfaceGetPixelFormat(surface);
	if (sfmt != 'BGRA' && sfmt != 'RGBA' && sfmt != 'L008' && sfmt != 'LA08' && sfmt != 'RGhA' &&
	    sfmt != 'w30r' && sfmt != 'L10r' && sfmt != 'R10B' && sfmt != '2C08') {
		lavlog("newTexture from an IOSurface: pixel format %#x: unsupported fourcc", sfmt);
		return nil;
	}
	w = msgU(desc, "width");
	h = msgU(desc, "height");
	fmt = msgU(desc, "pixelFormat");
	type = msgU(desc, "textureType");
	depth = msgU(desc, "depth");
	mips = msgU(desc, "mipmapLevelCount");
	samples = msgU(desc, "sampleCount");
	layers = msgU(desc, "arrayLength");
	if (type == 0 && h == 0) {
		h = 1;
	}
	sid = (uint32_t)IOSurfaceGetID(surface);
	if (lavOpen() && w > 0 && h > 0 && w <= 4096 && h <= 4096 &&
	    lavFmtFromMetal((uint32_t)fmt, &bpp) != 0xffu && (type == 2 || type == 0) &&
	    depth <= 1 && samples <= 1 && layers <= 1 &&
	    IOSurfaceGetWidth(surface) >= w && IOSurfaceGetHeight(surface) >= h &&
	    lavSurfaceInfo(sid, &zc) &&
	    (zc.address & 63u) == 0 && (zc.bytes_per_row & 63u) == 0 &&
	    zc.bytes_per_row >= w * bpp && (uint64_t)zc.bytes_per_row * h <= zc.size) {
		o = makeObject(gTextureClass, sizeof(struct texstate));
		if (o == nil) {
			return nil;
		}
		st = STATE(o, struct texstate);
		memset(st, 0, sizeof(*st));
		st->surface = (IOSurfaceRef)CFRetain(surface);
		st->surfaceId = sid;
		st->zeroCopy = YES;
		st->b.gpu = zc.address;
		st->b.len = zc.size;
		st->width = (uint32_t)w;
		st->height = (uint32_t)h;
		st->format = (uint32_t)fmt;
		st->pitch = zc.bytes_per_row;
		st->mips = mips > 0 ? (uint32_t)mips : 1u;
		st->bpp = bpp;
		st->texType = (uint32_t)type;
		st->usage = msgU(desc, "usage");
		st->storage = msgU(desc, "storageMode");
		lavSurfaceSync(sid, 1);
		st->lastSeed = IOSurfaceGetSeed(surface);
		st->seedValid = YES;
		if (zcLog < 8) {
			lavlog("zero-copy IOSurface id=%u %ux%u fmt %u pitch %u at GPU %#llx",
			    sid, st->width, st->height, st->format, st->pitch, (unsigned long long)st->b.gpu);
			zcLog++;
		}
		return o;
	}
	o = deviceNewTexture(self, cmd, desc);
	if (o == nil) {
		return nil;
	}
	st = STATE(o, struct texstate);
	if (IOSurfaceGetWidth(surface) < st->width || IOSurfaceGetHeight(surface) < st->height) {
		lavlog("newTexture from an IOSurface: the surface (%zux%zu) does not hold the texture (%ux%u)", IOSurfaceGetWidth(surface),
		    IOSurfaceGetHeight(surface), st->width, st->height);
		[o release];
		return nil;
	}
	st->surface = (IOSurfaceRef)CFRetain(surface);
	st->surfaceId = sid;
	st->seedValid = NO;
	lavdbg("texture over an IOSurface %zux%zu fmt %#x, row %zu bytes", IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface),
	    sfmt, IOSurfaceGetBytesPerRow(surface));
	return o;
}

static id
bufferNewTexture(id self, __unused SEL _cmd, id desc, uint64_t offset, uint64_t bytesPerRow)
{
	struct bufstate * bs = STATE(self, struct bufstate);
	uint64_t w = msgU(desc, "width"), h = msgU(desc, "height"), fmt = msgU(desc, "pixelFormat"), type = msgU(desc, "textureType");
	uint64_t depth = msgU(desc, "depth"), samples = msgU(desc, "sampleCount"), layers = msgU(desc, "arrayLength");
	uint32_t bpp = 0;
	struct texstate * st;
	id o;

	if (type == 0 && h == 0) {
		h = 1;
	}
	if (!lavOpen() || w == 0 || h == 0 || w > 4096 || h > 4096 ||
	    lavFmtFromMetal((uint32_t)fmt, &bpp) == 0xffu || (type != 2 && type != 0) || depth > 1 || samples > 1 || layers > 1) {
		lavlog("buffer newTexture: %llux%llu fmt %llu type %llu refused",
		    (unsigned long long)w, (unsigned long long)h, (unsigned long long)fmt, (unsigned long long)type);
		return nil;
	}
	if (bytesPerRow < w * bpp || offset > bs->b.len || bytesPerRow * h > bs->b.len - offset) {
		lavlog("buffer newTexture: offset %llu + %llu*%llu past buffer len %zu",
		    (unsigned long long)offset, (unsigned long long)bytesPerRow, (unsigned long long)h, bs->b.len);
		return nil;
	}
	o = makeObject(gTextureClass, sizeof(struct texstate));
	if (o == nil) {
		return nil;
	}
	st = STATE(o, struct texstate);
	memset(st, 0, sizeof(*st));
	st->backingBuffer = [self retain];
	st->backingOffset = offset;
	st->backingPitch = bytesPerRow;
	if ((bytesPerRow & 63u) == 0 && ((bs->b.gpu + offset) & 63u) == 0) {
		st->backingAlias = YES;
		st->b.gpu = bs->b.gpu + offset;
		st->b.cpu = (uint8_t *)bs->b.cpu + offset;
		st->b.len = (size_t)(bytesPerRow * h);
		st->pitch = (uint32_t)bytesPerRow;
	} else {
		size_t pitch = ((size_t)w * bpp + 63u) & ~(size_t)63u;
		size_t len = pitch * (size_t)h;
		BOOL ok;

		pthread_mutex_lock(&gGPULock);
		ok = lavBufNew((len + 4095u) & ~(size_t)4095u, &st->b);
		pthread_mutex_unlock(&gGPULock);
		if (!ok) {
			[o release];
			return nil;
		}
		st->backingAlias = NO;
		st->pitch = (uint32_t)pitch;
	}
	st->width = (uint32_t)w;
	st->height = (uint32_t)h;
	st->format = (uint32_t)fmt;
	st->mips = 1;
	st->bpp = bpp;
	st->texType = (uint32_t)type;
	st->usage = msgU(desc, "usage");
	st->storage = msgU(desc, "storageMode");
	return o;
}

static id
bufferNewLinearTexture(id self, SEL cmd, id desc, uint64_t offset, uint64_t bytesPerRow, __unused uint64_t bytesPerImage)
{
	return bufferNewTexture(self, cmd, desc, offset, bytesPerRow);
}

static void
cbPresent(id self, __unused SEL _cmd, id drawable)
{
	struct cbstate * st = STATE(self, struct cbstate);

	if (st->drawables == nil) {
		st->drawables = [NSMutableArray new];
	}
	[st->drawables addObject:drawable];
}

static void
cbPresentAt(id self, SEL cmd, id drawable, __unused double t)
{
	cbPresent(self, cmd, drawable);
}

static void
texDealloc(id self, __unused SEL _cmd)
{
	struct texstate * st = STATE(self, struct texstate);
	struct objc_super sup = { self, class_getSuperclass(gTextureClass) };

	if (!st->backingAlias && !st->zeroCopy && st->b.handle != 0) {
		pthread_mutex_lock(&gGPULock);
		gLavStat[1]++;
		if (st->b.slab < 0) {
			gLavStat[3]++;
		}
		lavBufFree(&st->b);
		pthread_mutex_unlock(&gGPULock);
	}
	[st->parentTex release];
	[st->backingBuffer release];
	if (st->surface != NULL) {
		CFRelease(st->surface);
	}
	[st->label release];
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("dealloc"));
}

static id
texNewView(id self, __unused SEL _cmd, uint64_t fmt)
{
	struct texstate * src = STATE(self, struct texstate);
	struct texstate * dst;
	uint32_t bpp = 0;
	id o;

	if (lavFmtFromMetal((uint32_t)fmt, &bpp) == 0xffu || bpp != src->bpp) {
		lavlog("newTextureViewWithPixelFormat:%llu refused (src fmt %u bpp %u)",
		    (unsigned long long)fmt, src->format, src->bpp);
		return nil;
	}
	o = makeObject(gTextureClass, sizeof(struct texstate));
	if (o == nil) {
		return nil;
	}
	dst = STATE(o, struct texstate);
	memset(dst, 0, sizeof(*dst));
	dst->parentTex = [self retain];
	if (src->surface != NULL) {
		dst->surface = (IOSurfaceRef)CFRetain(src->surface);
	}
	dst->backingAlias = YES;
	dst->zeroCopy = src->zeroCopy;
	dst->surfaceId = src->surfaceId;
	dst->b = src->b;
	dst->b.handle = 0;
	dst->width = src->width;
	dst->height = src->height;
	dst->format = (uint32_t)fmt;
	dst->pitch = src->pitch;
	dst->mips = src->mips;
	dst->bpp = bpp;
	dst->texType = src->texType;
	dst->lastSeed = src->lastSeed;
	dst->seedValid = src->seedValid;
	dst->usage = src->usage;
	dst->storage = src->storage;
	return o;
}

static id
texNewViewRange(id self, SEL cmd, uint64_t fmt, uint64_t texType, NSRange levels, NSRange slices)
{
	if ((texType != 2 && texType != 0) || levels.location != 0 || slices.location != 0) {
		lavlog("newTextureView fmt %llu type %llu levels %lu..%lu slices %lu..%lu refused",
		    (unsigned long long)fmt, (unsigned long long)texType,
		    (unsigned long)levels.location, (unsigned long)levels.length,
		    (unsigned long)slices.location, (unsigned long)slices.length);
		return nil;
	}
	return texNewView(self, cmd, fmt);
}

static IOSurfaceRef texIOSurface(id self, __unused SEL _cmd) { return STATE(self, struct texstate)->surface; }
static uint64_t texWidth(id self, __unused SEL _cmd) { return STATE(self, struct texstate)->width; }
static uint64_t texHeight(id self, __unused SEL _cmd) { return STATE(self, struct texstate)->height; }
static uint64_t texZero(__unused id self, __unused SEL _cmd) { return 0; }
static id texNil(__unused id self, __unused SEL _cmd) { return nil; }
static uint64_t texOne(__unused id self, __unused SEL _cmd) { return 1; }
static uint64_t texMips(id self, __unused SEL _cmd) { return STATE(self, struct texstate)->mips; }
static uint64_t texType(id self, __unused SEL _cmd) { return STATE(self, struct texstate)->texType; }
static uint64_t texFormat(id self, __unused SEL _cmd) { return STATE(self, struct texstate)->format; }
static uint64_t texUsage(id self, __unused SEL _cmd) { return STATE(self, struct texstate)->usage; }
static uint64_t texStorage(id self, __unused SEL _cmd) { return STATE(self, struct texstate)->storage; }
static uint64_t texSize(id self, __unused SEL _cmd) { return STATE(self, struct texstate)->b.len; }
static id texLabel(id self, __unused SEL _cmd) { return STATE(self, struct texstate)->label; }

static void
texSetLabel(id self, __unused SEL _cmd, id label)
{
	struct texstate * st = STATE(self, struct texstate);

	[st->label release];
	st->label = [label copy];
}

static BOOL
texMipLayout(const struct texstate * st, uint64_t level, size_t * outOff, uint32_t * outW, uint32_t * outH, size_t * outPitch)
{
	size_t off = 0;
	uint32_t mw = st->width, mh = st->height;
	size_t mp = st->pitch;

	if (level >= st->mips || level >= 16) {
		return NO;
	}
	for (uint64_t l = 0; l < level; l++) {
		off += mp * mh;
		mw = mw > 1 ? mw >> 1 : 1;
		mh = mh > 1 ? mh >> 1 : 1;
		mp = ((size_t)mw * st->bpp + 63u) & ~(size_t)63u;
	}
	if (off + mp * mh > st->b.len) {
		return NO;
	}
	if (outOff) *outOff = off;
	if (outW) *outW = mw;
	if (outH) *outH = mh;
	if (outPitch) *outPitch = mp;
	return YES;
}

static BOOL
texRegionOk(struct texstate * st, LavRegion r, uint64_t level)
{
	uint32_t mw = 0, mh = 0;

	if (level > 0 && st->zeroCopy) {
		return NO;
	}
	if (!texMipLayout(st, level, NULL, &mw, &mh, NULL)) {
		return NO;
	}
	return r.origin.x + r.size.width <= mw && r.origin.y + r.size.height <= mh;
}

static void
texGetBytes(id self, __unused SEL _cmd, void * dst, uint64_t pitch, LavRegion r, uint64_t level)
{
	struct texstate * st = STATE(self, struct texstate);
	size_t moff = 0, mpitch = 0;

	if (!texRegionOk(st, r, level)) {
		lavlog("getBytes: region outside the texture");
		return;
	}
	if (st->zeroCopy) {
		lavSurfaceSync(st->surfaceId, 1);
		if (IOSurfaceLock(st->surface, kIOSurfaceLockReadOnly, NULL) == 0) {
			uint8_t * base = IOSurfaceGetBaseAddress(st->surface);
			size_t sp = IOSurfaceGetBytesPerRow(st->surface);

			for (uint64_t y = 0; y < r.size.height; y++) {
				memcpy((uint8_t *)dst + y * pitch, base + (r.origin.y + y) * sp + r.origin.x * st->bpp,
				    r.size.width * st->bpp);
			}
			IOSurfaceUnlock(st->surface, kIOSurfaceLockReadOnly, NULL);
		}
		return;
	}
	texMipLayout(st, level, &moff, NULL, NULL, &mpitch);
	surfacePullIfDirty(st);
	for (uint64_t y = 0; y < r.size.height; y++) {
		memcpy((uint8_t *)dst + y * pitch, (uint8_t *)st->b.cpu + moff + (r.origin.y + y) * mpitch + r.origin.x * st->bpp,
		    r.size.width * st->bpp);
	}
}

static void
texGetBytesSlice(id self, SEL cmd, void * dst, uint64_t pitch, __unused uint64_t image, LavRegion r, uint64_t level, __unused uint64_t slice)
{
	texGetBytes(self, cmd, dst, pitch, r, level);
}

static void
texReplace(id self, __unused SEL _cmd, LavRegion r, uint64_t level, const void * src, uint64_t pitch)
{
	struct texstate * st = STATE(self, struct texstate);
	size_t moff = 0, mpitch = 0;

	if (!texRegionOk(st, r, level)) {
		lavlog("replaceRegion: region outside the texture");
		return;
	}
	if (st->zeroCopy) {
		if (IOSurfaceLock(st->surface, 0, NULL) == 0) {
			uint8_t * base = IOSurfaceGetBaseAddress(st->surface);
			size_t sp = IOSurfaceGetBytesPerRow(st->surface);

			for (uint64_t y = 0; y < r.size.height; y++) {
				memcpy(base + (r.origin.y + y) * sp + r.origin.x * st->bpp, (const uint8_t *)src + y * pitch,
				    r.size.width * st->bpp);
			}
			IOSurfaceUnlock(st->surface, 0, NULL);
			lavSurfaceSync(st->surfaceId, 1);
			st->lastSeed = IOSurfaceGetSeed(st->surface);
			st->seedValid = YES;
		}
		return;
	}
	texMipLayout(st, level, &moff, NULL, NULL, &mpitch);
	for (uint64_t y = 0; y < r.size.height; y++) {
		memcpy((uint8_t *)st->b.cpu + moff + (r.origin.y + y) * mpitch + r.origin.x * st->bpp, (const uint8_t *)src + y * pitch,
		    r.size.width * st->bpp);
	}
}

static void
texReplaceSlice(id self, SEL cmd, LavRegion r, uint64_t level, __unused uint64_t slice, const void * src, uint64_t pitch, __unused uint64_t image)
{
	texReplace(self, cmd, r, level, src, pitch);
}

static void
texGenerateMipmaps(id texture)
{
	struct texstate * st;

	if (texture == nil || object_getClass(texture) != gTextureClass) {
		return;
	}
	st = STATE(texture, struct texstate);
	if (st->mips <= 1 || st->zeroCopy || st->b.cpu == NULL) {
		return;
	}
	surfacePullIfDirty(st);
	for (uint32_t lvl = 1; lvl < st->mips && lvl < 16; lvl++) {
		size_t soff = 0, spitch = 0, doff = 0, dpitch = 0;
		uint32_t sw = 0, sh = 0, dw = 0, dh = 0;
		const uint8_t * sp;
		uint8_t * dp;

		if (!texMipLayout(st, lvl - 1, &soff, &sw, &sh, &spitch) ||
		    !texMipLayout(st, lvl, &doff, &dw, &dh, &dpitch)) {
			break;
		}
		sp = (const uint8_t *)st->b.cpu + soff;
		dp = (uint8_t *)st->b.cpu + doff;
		if (st->bpp == 4 && (st->format == PF_RGBA8 || st->format == PF_RGBA8_SRGB ||
		    st->format == PF_BGRA8 || st->format == PF_BGRA8_SRGB)) {
			for (uint32_t y = 0; y < dh; y++) {
				uint32_t y0 = y * 2, y1 = (y0 + 1 < sh) ? y0 + 1 : y0;
				const uint8_t * r0 = sp + (size_t)y0 * spitch;
				const uint8_t * r1 = sp + (size_t)y1 * spitch;
				uint8_t * dst = dp + (size_t)y * dpitch;
				for (uint32_t x = 0; x < dw; x++) {
					uint32_t x0 = x * 2, x1 = (x0 + 1 < sw) ? x0 + 1 : x0;
					const uint8_t * p00 = r0 + (size_t)x0 * 4;
					const uint8_t * p10 = r0 + (size_t)x1 * 4;
					const uint8_t * p01 = r1 + (size_t)x0 * 4;
					const uint8_t * p11 = r1 + (size_t)x1 * 4;
					uint8_t * out = dst + (size_t)x * 4;
					for (int c = 0; c < 4; c++) {
						out[c] = (uint8_t)((p00[c] + p10[c] + p01[c] + p11[c] + 2u) >> 2);
					}
				}
			}
		} else if (st->bpp == 1) {
			for (uint32_t y = 0; y < dh; y++) {
				uint32_t y0 = y * 2, y1 = (y0 + 1 < sh) ? y0 + 1 : y0;
				const uint8_t * r0 = sp + (size_t)y0 * spitch;
				const uint8_t * r1 = sp + (size_t)y1 * spitch;
				uint8_t * dst = dp + (size_t)y * dpitch;
				for (uint32_t x = 0; x < dw; x++) {
					uint32_t x0 = x * 2, x1 = (x0 + 1 < sw) ? x0 + 1 : x0;
					dst[x] = (uint8_t)((r0[x0] + r0[x1] + r1[x0] + r1[x1] + 2u) >> 2);
				}
			}
		} else {
			for (uint32_t y = 0; y < dh; y++) {
				uint32_t sy = (y * 2 < sh) ? y * 2 : sh - 1;
				const uint8_t * sr = sp + (size_t)sy * spitch;
				uint8_t * dr = dp + (size_t)y * dpitch;
				for (uint32_t x = 0; x < dw; x++) {
					uint32_t sx = (x * 2 < sw) ? x * 2 : sw - 1;
					memcpy(dr + (size_t)x * st->bpp, sr + (size_t)sx * st->bpp, st->bpp);
				}
			}
		}
	}
}

/* ---- the render pipeline state ---- */

#define RPIPE_GLOBAL_SPECS 128u

struct rpipe_spec {
	uint64_t hash;
	uint32_t nbufs;
	uint32_t bindings[LAVCC_MAX_UBER_BUFS];
	uint32_t lens[LAVCC_MAX_UBER_BUFS];
	uint8_t keys[LAVCC_MAX_UBER_BUFS][LAVCC_UBER_BUF_CAP];
	BOOL failed;
	struct lav5_stage vs, fs;
	struct lav5_link link;
	struct lbuf vcode, fcode;
};

static struct rpipe_spec gSpecCache[RPIPE_GLOBAL_SPECS];
static uint32_t gSpecCount;

struct rpipe {
	struct lav5_blend blend[8];
	id vfn, ffn;                            /* retained */
	struct lav5_stage vs, fs;
	struct lav5_link link;
	struct lbuf vcode, fcode;
	uint32_t nattr;
	struct lav5_attr attr[16];
	uint32_t stride[LAV5_MAX_BUFFERS];
	id label;
	/* uber-shader specialization on small constant buffers (e.g. CoreAnimation's FragmentShaderConfig) */
	BOOL fs_deferred;
	uint32_t spec_nbufs;
	struct lavcc_uber_buf spec_bufs[LAVCC_MAX_UBER_BUFS];
};

static BOOL
codeBufLocked(struct lbuf * b, const struct lav5_kernel * k)
{
	size_t len = (size_t)k->instrlen * 128;
	BOOL ok;

	if (len < (size_t)k->nwords * 4) {
		len = (size_t)k->nwords * 4;
	}
	ok = lavBufNew((len + 4095) & ~(size_t)4095, b);
	if (ok) {
		memset(b->cpu, 0, b->len);
		memcpy(b->cpu, k->words, (size_t)k->nwords * 4);
	}
	return ok;
}

static BOOL
codeBuf(struct lbuf * b, const struct lav5_kernel * k)
{
	BOOL ok;

	pthread_mutex_lock(&gGPULock);
	ok = codeBufLocked(b, k);
	pthread_mutex_unlock(&gGPULock);
	return ok;
}

/* Metal's MTLVertexFormat to an a5xx one: float, float2, float3, float4, uchar4Normalized */
static BOOL
vertexFormat(uint64_t f, uint32_t * fmt, uint32_t * isfloat)
{
	*isfloat = 1;
	switch (f) {
	case 28: *fmt = 74; return YES;
	case 29: *fmt = 103; return YES;
	case 30: *fmt = 116; return YES;
	case 31: *fmt = 130; return YES;
	case 9: *fmt = 48; return YES;
	case 25: *fmt = 69; return YES;
	case 26: *fmt = 90; return YES;
	case 27: *fmt = 98; return YES;
	}
	return NO;
}

static BOOL
readBlend(id desc, uint64_t index, struct lav5_blend * out)
{
	id ca = msgAt(msg0(desc, "colorAttachments"), "objectAtIndexedSubscript:", index);
	static const uint8_t factor[15] = { 0, 1, 4, 5, 6, 7, 8, 9, 10, 11, 16, 12, 13, 14, 15 };
	uint64_t wm = msgU(ca, "writeMask");

	memset(out, 0, sizeof(*out));
	out->writemask = ((wm >> 3) & 1) | (((wm >> 2) & 1) << 1) | (((wm >> 1) & 1) << 2) | ((wm & 1) << 3);
	out->enable = msgU(ca, "isBlendingEnabled") & 0xff ? 1 : 0;
	if (out->enable) {
		uint64_t f[4] = { msgU(ca, "sourceRGBBlendFactor"), msgU(ca, "destinationRGBBlendFactor"),
		    msgU(ca, "sourceAlphaBlendFactor"), msgU(ca, "destinationAlphaBlendFactor") };
		uint64_t ops[2] = { msgU(ca, "rgbBlendOperation"), msgU(ca, "alphaBlendOperation") };

		for (int i = 0; i < 4; i++) {
			if (f[i] >= 15) {
				lavlog("render pipeline: blend factor %llu is not served", (unsigned long long)f[i]);
				return NO;
			}
		}
		for (int i = 0; i < 2; i++) {
			if (ops[i] > 4) {
				lavlog("render pipeline: blend operation %llu is not served", (unsigned long long)ops[i]);
				return NO;
			}
		}
		out->rgb_src = factor[f[0]];
		out->rgb_dst = factor[f[1]];
		out->a_src = factor[f[2]];
		out->a_dst = factor[f[3]];
		out->rgb_op = (uint32_t)ops[0];
		out->a_op = (uint32_t)ops[1];
	}
	return YES;
}

/*
 * Compiling a pipeline takes seconds (QuartzCore's fixed_frag_lph_cph is 26000 words), and backboardd needs dozens at start. The
 * compiled stages are kept in /var/tmp/lavmetal-cache, one file per vertex/fragment pair, keyed by the two metallibs and the
 * function names and by this plug-in build (the compiler changes with it).
 */
/* x00qd: /var/tmp is emptied at every boot, and backboardd (mobile, sandboxed) may write only its own Caches directory */
#define PIPE_CACHE_DIR "/var/mobile/Library/Caches/com.apple.backboardd"
#define PIPE_CACHE_MAGIC 0x4c56433au

static uint64_t
pipeKeyHash(struct fnstate * vs, struct fnstate * fs, const struct lavcc_uber_val * uvals, uint32_t nuvals)
{
	uint64_t h = 0xcbf29ce484222325ull;
	const char * stamp = "lavcc-v13";

	h = lavHash64(h, stamp, strlen(stamp));
	h = lavHash64(h, &STATE(vs->library, struct libstate)->hash, 8);
	h = lavHash64(h, &STATE(fs->library, struct libstate)->hash, 8);
	h = lavHash64(h, [vs->name UTF8String], strlen([vs->name UTF8String]) + 1);
	h = lavHash64(h, [fs->name UTF8String], strlen([fs->name UTF8String]) + 1);
	h = lavHash64(h, &vs->nfcs, sizeof(vs->nfcs));
	if (vs->nfcs > 0 && vs->fcs != NULL) {
		h = lavHash64(h, vs->fcs, vs->nfcs * sizeof(*vs->fcs));
	}
	h = lavHash64(h, &fs->nfcs, sizeof(fs->nfcs));
	if (fs->nfcs > 0 && fs->fcs != NULL) {
		h = lavHash64(h, fs->fcs, fs->nfcs * sizeof(*fs->fcs));
	}
	if (uvals != NULL && nuvals > 0) {
		h = lavHash64(h, &nuvals, sizeof(nuvals));
		for (uint32_t i = 0; i < nuvals; i++) {
			h = lavHash64(h, &uvals[i].binding, sizeof(uvals[i].binding));
			h = lavHash64(h, &uvals[i].len, sizeof(uvals[i].len));
			if (uvals[i].bytes != NULL && uvals[i].len > 0) {
				h = lavHash64(h, uvals[i].bytes, uvals[i].len);
			}
		}
	}
	return h;
}

static void
pipeCachePathSpec(struct fnstate * vs, struct fnstate * fs, const struct lavcc_uber_val * uvals, uint32_t nuvals,
    char * path, size_t n)
{
	uint64_t h = pipeKeyHash(vs, fs, uvals, nuvals);

	snprintf(path, n, PIPE_CACHE_DIR "/lavm-%016llx.pipe", (unsigned long long)h);
}

static BOOL
pipeReadStage(FILE * f, struct lav5_stage * st)
{
	uint32_t * w, * imm;
	uint32_t nw, ni;

	if (fread(st, sizeof(*st), 1, f) != 1) {
		return NO;
	}
	nw = st->k.nwords;
	ni = st->k.nimm;
	if (nw == 0 || nw > (1u << 20) || ni > (1u << 16)) {
		return NO;
	}
	w = malloc(nw * 4);
	imm = ni != 0 ? malloc(ni * 4) : NULL;
	if (fread(w, 4, nw, f) != nw || (ni != 0 && fread(imm, 4, ni, f) != ni)) {
		free(w);
		free(imm);
		return NO;
	}
	st->k.words = w;
	st->k.imm = imm;
	return YES;
}

static BOOL
pipeCacheLoadSpec(struct fnstate * vs, struct fnstate * fs, const struct lavcc_uber_val * uvals, uint32_t nuvals,
    struct lav5_stage * out_vs, struct lav5_stage * out_fs, struct lav5_link * out_link,
    struct lavcc_uber_buf * out_ubufs, uint32_t * out_nubufs)
{
	char path[160];
	uint32_t magic = 0, nb = 0;
	FILE * f;
	BOOL ok;

	pipeCachePathSpec(vs, fs, uvals, nuvals, path, sizeof(path));
	f = fopen(path, "rb");
	if (f == NULL) {
		return NO;
	}
	ok = fread(&magic, 4, 1, f) == 1 && magic == PIPE_CACHE_MAGIC && fread(out_link, sizeof(*out_link), 1, f) == 1 &&
	    pipeReadStage(f, out_vs) && pipeReadStage(f, out_fs);
	if (ok && nuvals == 0) {
		ok = fread(&nb, sizeof(nb), 1, f) == 1 && nb <= LAVCC_MAX_UBER_BUFS &&
		    (nb == 0 || (out_ubufs != NULL && fread(out_ubufs, sizeof(*out_ubufs), nb, f) == nb));
		if (ok && out_nubufs != NULL) {
			*out_nubufs = nb;
		}
	}
	fclose(f);
	if (!ok) {
		lavcc_stage_free(out_vs);
		lavcc_stage_free(out_fs);
		memset(out_vs, 0, sizeof(*out_vs));
		memset(out_fs, 0, sizeof(*out_fs));
		return NO;
	}
	if (nuvals == 0) {
		lavlog("pipeline cache: %s + %s (fc %u+%u, spec bufs %u)", [vs->name UTF8String], [fs->name UTF8String],
		    vs->nfcs, fs->nfcs, nb);
	}
	return YES;
}

static BOOL
pipeCacheLoad(struct fnstate * vs, struct fnstate * fs, struct rpipe * rp)
{
	return pipeCacheLoadSpec(vs, fs, NULL, 0, &rp->vs, &rp->fs, &rp->link, rp->spec_bufs, &rp->spec_nbufs);
}

static void
pipeWriteStage(FILE * f, const struct lav5_stage * st)
{
	struct lav5_stage c = *st;

	c.k.words = NULL;
	c.k.imm = NULL;
	fwrite(&c, sizeof(c), 1, f);
	fwrite(st->k.words, 4, st->k.nwords, f);
	if (st->k.nimm != 0) {
		fwrite(st->k.imm, 4, st->k.nimm, f);
	}
}

static void
pipeCacheStoreSpec(struct fnstate * vs, struct fnstate * fs, const struct lavcc_uber_val * uvals, uint32_t nuvals,
    const struct lav5_stage * st_vs, const struct lav5_stage * st_fs, const struct lav5_link * st_link,
    const struct lavcc_uber_buf * ubufs, uint32_t nubufs)
{
	char path[160], tmp[176];
	uint32_t magic = PIPE_CACHE_MAGIC;
	FILE * f;

	(void)mkdir(PIPE_CACHE_DIR, 0755);     /* x00qd: backboardd's own directory: exists, keep its mode */
	pipeCachePathSpec(vs, fs, uvals, nuvals, path, sizeof(path));
	snprintf(tmp, sizeof(tmp), "%s.%d", path, (int)getpid());
	f = fopen(tmp, "wb");
	if (f == NULL) {
		return;
	}
	fwrite(&magic, 4, 1, f);
	fwrite(st_link, sizeof(*st_link), 1, f);
	pipeWriteStage(f, st_vs);
	pipeWriteStage(f, st_fs);
	if (nuvals == 0) {
		fwrite(&nubufs, sizeof(nubufs), 1, f);
		if (nubufs > 0 && ubufs != NULL) {
			fwrite(ubufs, sizeof(*ubufs), nubufs, f);
		}
	}
	if (fclose(f) == 0) {
		rename(tmp, path);
	} else {
		unlink(tmp);
	}
}

static void
pipeCacheStore(struct fnstate * vs, struct fnstate * fs, struct rpipe * rp)
{
	pipeCacheStoreSpec(vs, fs, NULL, 0, &rp->vs, &rp->fs, &rp->link, rp->spec_bufs, rp->spec_nbufs);
}

static id
makeRenderPipeline(id desc, NSError ** err)
{
	id vf = msg0(desc, "vertexFunction"), ff = msg0(desc, "fragmentFunction");
	id vd = msg0(desc, "vertexDescriptor");
	struct fnstate * vs, * fs;
	struct rpipe * rp;
	char why[256] = "";
	id o;
	int ok;

	if (vf == nil || ff == nil || !lavOpen()) {
		lavError(err, @"MTLLibraryErrorDomain", "a render pipeline needs a vertex and a fragment function");
		return nil;
	}
	vs = STATE(vf, struct fnstate);
	fs = STATE(ff, struct fnstate);
	if (vs->type != 0 || fs->type != 1) {
		lavError(err, @"MTLLibraryErrorDomain", "wrong kinds of functions");
		return nil;
	}
	o = makeObject(gRenderPipeClass, sizeof(struct rpipe));
	if (o == nil) {
		return nil;
	}
	rp = STATE(o, struct rpipe);
	memset(rp, 0, sizeof(*rp));
	pthread_mutex_lock(&gCCLock);
	ok = pipeCacheLoad(vs, fs, rp);
	if (!ok) {
		const char * fname = [fs->name UTF8String];
		BOOL deferred = NO;

		if (fs->is_generic && strncmp(fname, "fixed_frag_", 11) == 0) {
			uint32_t nb = 0, nifs = 0;
			char sum[256] = "", uwhy[256] = "";

			if (lavcc_uber_info(STATE(fs->library, struct libstate)->lib, fname, fs->fcs, fs->nfcs,
			    rp->spec_bufs, &nb, &nifs, sum, sizeof(sum), uwhy, sizeof(uwhy)) && nifs >= 64 && nb > 0) {
				ok = lavcc_compile_vs(STATE(vs->library, struct libstate)->lib, [vs->name UTF8String], vs->fcs, vs->nfcs,
				    &rp->vs, why, sizeof(why));
				if (ok) {
					rp->spec_nbufs = nb;
					rp->fs_deferred = YES;
					deferred = YES;
					lavlog("render pipeline %s + %s (fc %u+%u): deferred uber-shader (vs %u words), ubos: %s",
					    [vs->name UTF8String], fname, vs->nfcs, fs->nfcs, rp->vs.k.nwords, sum);
				}
			}
		}
		if (!deferred && !ok) {
			ok = lavcc_compile_program(STATE(vs->library, struct libstate)->lib, [vs->name UTF8String], vs->fcs, vs->nfcs,
			    STATE(fs->library, struct libstate)->lib, fname, fs->fcs, fs->nfcs,
			    &rp->vs, &rp->fs, &rp->link, why, sizeof(why));
			if (ok && rp->fs.k.nwords >= 4096) {
				uint32_t nb = 0, nifs = 0;
				char sum[256] = "", uwhy[256] = "";

				if (lavcc_uber_info(STATE(fs->library, struct libstate)->lib, fname, fs->fcs, fs->nfcs,
				    rp->spec_bufs, &nb, &nifs, sum, sizeof(sum), uwhy, sizeof(uwhy)) && nb > 0) {
					rp->spec_nbufs = nb;
					lavlog("render pipeline %s + %s (fc %u+%u): uber-shader (%u fs words), ubos: %s",
					    [vs->name UTF8String], fname, vs->nfcs, fs->nfcs, rp->fs.k.nwords, sum);
				} else {
					lavlog("render pipeline %s + %s (fc %u+%u): uber-shader (%u fs words), no UBO spec: %s",
					    [vs->name UTF8String], fname, vs->nfcs, fs->nfcs, rp->fs.k.nwords, uwhy);
				}
			}
			if (ok) {
				pipeCacheStore(vs, fs, rp);
			}
		}
	}
	pthread_mutex_unlock(&gCCLock);
	if (!ok) {
		lavlog("render pipeline %s + %s: the compiler refused it: %s", [vs->name UTF8String], [fs->name UTF8String], why);
		lavError(err, @"MTLLibraryErrorDomain", why);
		[o release];
		return nil;
	}
	/* the attributes the vertex function reads, from the vertex descriptor */
	for (uint32_t j = 0; j < rp->vs.nin; j++) {
		const struct lav5_io * in = &rp->vs.in[j];
		id a, l;
		uint32_t fmt, isfloat, buffer;

		if (in->sysval || in->compmask == 0 || in->slot < 15) {
			continue;
		}
		if (rp->nattr >= 16 || vd == nil) {
			lavlog("render pipeline: attribute %u is read but the vertex descriptor has none", in->slot - 15);
			goto refuse;
		}
		a = msgAt(msg0(vd, "attributes"), "objectAtIndexedSubscript:", in->slot - 15);
		buffer = (uint32_t)msgU(a, "bufferIndex");
		if (!vertexFormat(msgU(a, "format"), &fmt, &isfloat) || buffer >= LAV5_MAX_BUFFERS) {
			lavlog("render pipeline: attribute %u has vertex format %llu (not served) or buffer %u", in->slot - 15,
			    (unsigned long long)msgU(a, "format"), buffer);
			goto refuse;
		}
		rp->attr[rp->nattr++] = (struct lav5_attr){ in->slot - 15, fmt, (uint32_t)msgU(a, "offset"), buffer, isfloat, 0 };
		l = msgAt(msg0(vd, "layouts"), "objectAtIndexedSubscript:", buffer);
		if (msgU(l, "stepFunction") != 1) {
			lavlog("render pipeline: buffer %u steps per instance or constant: not served", buffer);
			goto refuse;
		}
		rp->stride[buffer] = (uint32_t)msgU(l, "stride");
	}
	if (rp->nattr != rp->vs.nattr) {
		lavlog("render pipeline: the vertex function has %u attributes, the descriptor gave %u", rp->vs.nattr, rp->nattr);
		goto refuse;
	}
	if (!codeBuf(&rp->vcode, &rp->vs.k) || (!rp->fs_deferred && !codeBuf(&rp->fcode, &rp->fs.k))) {
		lavError(err, @"MTLLibraryErrorDomain", "no memory for the code");
		[o release];
		return nil;
	}
	/* blending and the write mask, from each colour attachment */
	for (uint64_t ai = 0; ai < 8; ai++) {
		if (!readBlend(desc, ai, &rp->blend[ai])) {
			goto refuse;
		}
	}
	rp->vfn = [vf retain];
	rp->ffn = [ff retain];
	lavlog("render pipeline %s + %s: %u+%u words%s, %u attrs, ubo=%u(r=%u,p=%d) ssbo=%u tex=%u nc=%u pvt=%u%s",
	    [vs->name UTF8String], [fs->name UTF8String], rp->vs.k.nwords, rp->fs.k.nwords, rp->fs_deferred ? " (deferred)" : "",
	    rp->nattr, rp->fs.k.num_ubos, rp->fs.k.nranges, rp->fs.k.ubo_ptrs_vec4, rp->fs.k.num_ssbos, rp->fs.num_tex_slots,
	    rp->fs.ncolor, rp->fs.k.pvtmem_size, rp->fs.fb_read ? " (fbRead)" : "");
	return o;
refuse:
	lavError(err, @"MTLLibraryErrorDomain", "the render pipeline uses something this driver does not serve (see the log)");
	[o release];
	return nil;
}

static id
deviceNewRenderPipeline(__unused id self, __unused SEL _cmd, id desc, NSError ** err)
{
	return makeRenderPipeline(desc, err);
}

static id
deviceNewRenderPipelineOptions(__unused id self, __unused SEL _cmd, id desc, __unused uint64_t options, id * reflection, NSError ** err)
{
	if (reflection != NULL) {
		*reflection = nil;
	}
	return makeRenderPipeline(desc, err);
}

static void
deviceNewRenderPipelineAsync(__unused id self, __unused SEL _cmd, id desc, id handler)
{
	NSError * err = nil;
	id p = makeRenderPipeline(desc, &err);

	((LavPipelineDone)handler)(p, err);
	[p release];
}

static void
rpDealloc(id self, __unused SEL _cmd)
{
	struct rpipe * st = STATE(self, struct rpipe);
	struct objc_super sup = { self, class_getSuperclass(gRenderPipeClass) };

	lavdbg("render pipeline freed (code handles %u, %u)", st->vcode.handle, st->fcode.handle);
	pthread_mutex_lock(&gGPULock);
	if (st->vcode.handle != 0) {
		lavBufFree(&st->vcode);
	}
	if (st->fcode.handle != 0) {
		lavBufFree(&st->fcode);
	}
	pthread_mutex_unlock(&gGPULock);
	lavcc_stage_free(&st->vs);
	lavcc_stage_free(&st->fs);
	[st->vfn release];
	[st->ffn release];
	[st->label release];
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("dealloc"));
}

static id rpLabel(id self, __unused SEL _cmd) { return STATE(self, struct rpipe)->label; }

static void
rpSetLabel(id self, __unused SEL _cmd, id label)
{
	struct rpipe * st = STATE(self, struct rpipe);

	[st->label release];
	st->label = [label copy];
}

/* ---- the render encoder ---- */

struct renc {
	id commandBuffer;                       /* retained */
	BOOL ended;
	id label;
	id target;                              /* retained */
	id xtarget[8];                          /* retained: colour targets 1.. */
	id depthTarget;                         /* retained: depth attachment texture */
	uint32_t depthTest, depthWrite, depthFunc;
	id pipeline;                            /* retained */
	id vbuf[LAV5_MAX_BUFFERS];
	uint64_t voff[LAV5_MAX_BUFFERS];
	uint8_t * vbytes[LAV5_MAX_BUFFERS];
	uint32_t vblen[LAV5_MAX_BUFFERS];
	id fbuf[LAV5_MAX_BUFFERS];
	uint64_t foff[LAV5_MAX_BUFFERS];
	uint8_t * fbytes[LAV5_MAX_BUFFERS];
	uint32_t fblen[LAV5_MAX_BUFFERS];
	float viewport[6];
	uint32_t scissor[4];
	uint32_t cull, front_cw;
	id ftex[16], fsamp[16];
	float blend_color[4];
};

static id
cbRenderEncoder(id self, __unused SEL _cmd, id passdesc)
{
	id atts = msg0(passdesc, "colorAttachments");
	id att = msgAt(atts, "objectAtIndexedSubscript:", 0);
	id tex = msg0(att, "texture");
	id datt = msg0(passdesc, "depthAttachment");
	id dtex = msg0(datt, "texture");
	id e;
	struct renc * re;
	struct texstate * ts;

	if (tex == nil || object_getClass(tex) != gTextureClass) {
		lavlog("renderCommandEncoder: colour attachment 0 is not a texture of this driver (drawables come with M5.5)");
		return nil;
	}
	e = makeObject(gRenderClass, sizeof(struct renc));
	if (e == nil) {
		return nil;
	}
	re = STATE(e, struct renc);
	memset(re, 0, sizeof(*re));
	re->commandBuffer = [self retain];
	re->target = [tex retain];
	re->depthFunc = 7u; /* MTLCompareFunctionAlways */
	ts = STATE(tex, struct texstate);
	if (dtex != nil) {
		if (object_getClass(dtex) == gTextureClass && STATE(dtex, struct texstate)->width == ts->width &&
		    STATE(dtex, struct texstate)->height == ts->height &&
		    a5xxDepthFmtFromMetal(STATE(dtex, struct texstate)->format) != 0) {
			re->depthTarget = [dtex retain];
			if (msgU(datt, "loadAction") == 2) {
				struct op * dop = cbAddOp(STATE(self, struct cbstate));
				double cd = ((double (*)(id, SEL))objc_msgSend)(datt, sel_registerName("clearDepth"));

				dop->kind = OP_CLEAR;
				dop->dst = [dtex retain];
				dop->clear[0] = cd;
			}
		} else {
			lavlog("renderCommandEncoder: depth attachment incompatible (ignored)");
		}
	}
	for (uint64_t i = 1; i < 8; i++) {
		id a = msgAt(atts, "objectAtIndexedSubscript:", i), t = msg0(a, "texture");

		if (t == nil) {
			continue;
		}
		if (object_getClass(t) != gTextureClass || STATE(t, struct texstate)->width != ts->width ||
		    STATE(t, struct texstate)->height != ts->height) {
			lavlog("renderCommandEncoder: colour attachment %llu is not a texture of this driver of the same size as attachment 0", (unsigned long long)i);
			continue;
		}
		re->xtarget[i] = [t retain];
		if (msgU(a, "loadAction") == 2) {
			struct op * cop = cbAddOp(STATE(self, struct cbstate));
			LavClear c = ((LavClear (*)(id, SEL))objc_msgSend)(a, sel_registerName("clearColor"));

			cop->kind = OP_CLEAR;
			cop->dst = [t retain];
			cop->clear[0] = c.r;
			cop->clear[1] = c.g;
			cop->clear[2] = c.b;
			cop->clear[3] = c.a;
		}
	}
	re->viewport[2] = (float)ts->width;
	re->viewport[3] = (float)ts->height;
	re->viewport[5] = 1;
	re->scissor[2] = ts->width;
	re->scissor[3] = ts->height;
	re->front_cw = 1;
	if (msgU(att, "loadAction") == 1 && ts->surface != NULL) {
		surfacePullIfDirty(ts);
	}
	if (msgU(att, "loadAction") == 2) {
		struct op * op = cbAddOp(STATE(self, struct cbstate));
		LavClear c = ((LavClear (*)(id, SEL))objc_msgSend)(att, sel_registerName("clearColor"));

		op->kind = OP_CLEAR;
		op->dst = [tex retain];
		op->clear[0] = c.r;
		op->clear[1] = c.g;
		op->clear[2] = c.b;
		op->clear[3] = c.a;
	}
	return [e autorelease];
}

static void
rencDealloc(id self, __unused SEL _cmd)
{
	struct renc * re = STATE(self, struct renc);
	struct objc_super sup = { self, class_getSuperclass(gRenderClass) };

	for (int i = 0; i < LAV5_MAX_BUFFERS; i++) {
		[re->vbuf[i] release];
		[re->fbuf[i] release];
		free(re->vbytes[i]);
		free(re->fbytes[i]);
	}
	for (int i = 0; i < 16; i++) {
		[re->ftex[i] release];
		[re->fsamp[i] release];
	}
	for (int i = 0; i < 8; i++) {
		[re->xtarget[i] release];
	}
	[re->depthTarget release];
	[re->pipeline release];
	[re->target release];
	[re->commandBuffer release];
	[re->label release];
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("dealloc"));
}

static void
rencSetPipeline(id self, __unused SEL _cmd, id pipeline)
{
	struct renc * re = STATE(self, struct renc);

	[pipeline retain];
	[re->pipeline release];
	re->pipeline = pipeline;
}

static void
rencBind(id * bufs, uint64_t * offs, uint8_t ** bytes, uint32_t * blen, id buffer, uint64_t offset, uint64_t index)
{
	if (index >= LAV5_MAX_BUFFERS) {
		lavlog("setBuffer at index %llu: the table holds %d", (unsigned long long)index, LAV5_MAX_BUFFERS);
		return;
	}
	[buffer retain];
	[bufs[index] release];
	bufs[index] = buffer;
	offs[index] = offset;
	free(bytes[index]);
	bytes[index] = NULL;
	blen[index] = 0;
}

static void
rencBindBytes(id * bufs, uint8_t ** bytes, uint32_t * blen, const void * data, uint64_t length, uint64_t index)
{
	if (index >= LAV5_MAX_BUFFERS || length == 0 || length > 4096) {
		lavlog("setBytes of %llu at index %llu refused", (unsigned long long)length, (unsigned long long)index);
		return;
	}
	[bufs[index] release];
	bufs[index] = nil;
	free(bytes[index]);
	bytes[index] = malloc((size_t)length);
	memcpy(bytes[index], data, (size_t)length);
	blen[index] = (uint32_t)length;
}

static void
rencSetVBuffer(id self, __unused SEL _cmd, id buffer, uint64_t offset, uint64_t index)
{
	struct renc * re = STATE(self, struct renc);

	rencBind(re->vbuf, re->voff, re->vbytes, re->vblen, buffer, offset, index);
}

static void
rencSetFBuffer(id self, __unused SEL _cmd, id buffer, uint64_t offset, uint64_t index)
{
	struct renc * re = STATE(self, struct renc);

	rencBind(re->fbuf, re->foff, re->fbytes, re->fblen, buffer, offset, index);
}

static void
rencSetVOffset(id self, __unused SEL _cmd, uint64_t offset, uint64_t index)
{
	if (index < LAV5_MAX_BUFFERS) {
		STATE(self, struct renc)->voff[index] = offset;
	}
}

static void
rencSetFOffset(id self, __unused SEL _cmd, uint64_t offset, uint64_t index)
{
	if (index < LAV5_MAX_BUFFERS) {
		STATE(self, struct renc)->foff[index] = offset;
	}
}

static void
rencSetVBytes(id self, __unused SEL _cmd, const void * data, uint64_t length, uint64_t index)
{
	struct renc * re = STATE(self, struct renc);

	rencBindBytes(re->vbuf, re->vbytes, re->vblen, data, length, index);
}

static void
rencSetFBytes(id self, __unused SEL _cmd, const void * data, uint64_t length, uint64_t index)
{
	struct renc * re = STATE(self, struct renc);

	rencBindBytes(re->fbuf, re->fbytes, re->fblen, data, length, index);
}

static void
rencSetViewport(id self, __unused SEL _cmd, LavViewport v)
{
	struct renc * re = STATE(self, struct renc);

	re->viewport[0] = (float)v.x;
	re->viewport[1] = (float)v.y;
	re->viewport[2] = (float)v.w;
	re->viewport[3] = (float)v.h;
	re->viewport[4] = (float)v.znear;
	re->viewport[5] = (float)v.zfar;
}

static void
rencSetScissor(id self, __unused SEL _cmd, LavScissor r)
{
	struct renc * re = STATE(self, struct renc);

	re->scissor[0] = (uint32_t)r.x;
	re->scissor[1] = (uint32_t)r.y;
	re->scissor[2] = (uint32_t)r.w;
	re->scissor[3] = (uint32_t)r.h;
}

static void
rencSetFTexture(id self, __unused SEL _cmd, id tex, uint64_t index)
{
	struct renc * re = STATE(self, struct renc);

	if (index >= 16) {
		lavlog("setFragmentTexture at index %llu: the table holds 16", (unsigned long long)index);
		return;
	}
	if (tex != nil && object_getClass(tex) != gTextureClass) {
		lavlog("setFragmentTexture: not a texture of this driver");
		return;
	}
	[tex retain];
	[re->ftex[index] release];
	re->ftex[index] = tex;
}

static void
rencSetFSampler(id self, __unused SEL _cmd, id samp, uint64_t index)
{
	struct renc * re = STATE(self, struct renc);

	if (index >= 16) {
		lavlog("setFragmentSamplerState at index %llu: the table holds 16", (unsigned long long)index);
		return;
	}
	[samp retain];
	[re->fsamp[index] release];
	re->fsamp[index] = samp;
}

static void
rencSetFSamplerLod(id self, SEL cmd, id samp, __unused float lo, __unused float hi, uint64_t index)
{
	rencSetFSampler(self, cmd, samp, index);
}

static void
rencSetFTextures(id self, SEL cmd, const id * texs, NSRange range)
{
	for (NSUInteger i = 0; i < range.length; i++) {
		rencSetFTexture(self, cmd, texs[i], range.location + i);
	}
}

static void
rencSetFSamplers(id self, SEL cmd, const id * samps, NSRange range)
{
	for (NSUInteger i = 0; i < range.length; i++) {
		rencSetFSampler(self, cmd, samps[i], range.location + i);
	}
}

static void
rencSetVTexture(__unused id self, __unused SEL _cmd, __unused id tex, __unused uint64_t index)
{
	lavlog("setVertexTexture: sampling in the vertex stage is not served");
}

static void
rencSetBlendColor(id self, __unused SEL _cmd, float r, float g, float b, float a)
{
	struct renc * re = STATE(self, struct renc);

	re->blend_color[0] = r;
	re->blend_color[1] = g;
	re->blend_color[2] = b;
	re->blend_color[3] = a;
}

/* ---- samplers ---- */

static id
deviceNewSampler(__unused id self, __unused SEL _cmd, id desc)
{
	id o = makeObject(gSamplerClass, sizeof(struct lav5_samp));
	struct lav5_samp * sp;
	uint64_t mode[2] = { msgU(desc, "sAddressMode"), msgU(desc, "tAddressMode") };
	uint32_t wrap[2];

	if (o == nil) {
		return nil;
	}
	for (int i = 0; i < 2; i++) {
		wrap[i] = mode[i] == 2 ? 0 : mode[i] == 3 ? 2 : (mode[i] == 4 || mode[i] == 5) ? 3 : 1;
		if (mode[i] > 5) {
			lavlog("newSamplerState: address mode %llu approximated by clamp to edge", (unsigned long long)mode[i]);
		}
	}
	sp = STATE(o, struct lav5_samp);
	memset(sp, 0, sizeof(*sp));
	sp->mag = msgU(desc, "magFilter") == 1;
	sp->min = msgU(desc, "minFilter") == 1;
	sp->mip_linear = msgU(desc, "mipFilter") == 2;
	sp->wrap_s = wrap[0];
	sp->wrap_t = wrap[1];
	sp->unnorm = !(msgU(desc, "normalizedCoordinates") & 0xff);
	sp->valid = 1;
	return o;
}

static id sampLabel(__unused id self, __unused SEL _cmd) { return nil; }
static void sampSetLabel(__unused id self, __unused SEL _cmd, __unused id label) { }

/* ---- depth/stencil states ---- */

struct dss_state {
	id label;
	uint32_t compareFunc;
	BOOL writeEnabled;
};

static id
deviceNewDepthStencil(__unused id self, __unused SEL _cmd, id desc)
{
	id o = makeObject(gDepthStencilClass, sizeof(struct dss_state));
	struct dss_state * ds;
	uint64_t fn;
	id lbl;

	if (o == nil) {
		return nil;
	}
	ds = STATE(o, struct dss_state);
	memset(ds, 0, sizeof(*ds));
	fn = msgU(desc, "depthCompareFunction");
	ds->compareFunc = fn <= 7u ? (uint32_t)fn : 7u;
	ds->writeEnabled = (msgU(desc, "isDepthWriteEnabled") & 0xff) != 0;
	lbl = msg0(desc, "label");
	if (lbl != nil) {
		ds->label = [lbl copy];
	}
	return o;
}

static id dssLabel(id self, __unused SEL _cmd) { return STATE(self, struct dss_state)->label; }

static void
dssDealloc(id self, __unused SEL _cmd)
{
	struct dss_state * ds = STATE(self, struct dss_state);
	struct objc_super sup = { self, class_getSuperclass(gDepthStencilClass) };

	[ds->label release];
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("dealloc"));
}

static void
rencSetDepthStencil(id self, __unused SEL _cmd, id dss)
{
	struct renc * re = STATE(self, struct renc);

	if (dss == nil || object_getClass(dss) != gDepthStencilClass) {
		re->depthTest = 0;
		re->depthWrite = 0;
		re->depthFunc = 7u;
		return;
	}
	{
		struct dss_state * ds = STATE(dss, struct dss_state);

		re->depthFunc = ds->compareFunc;
		re->depthWrite = ds->writeEnabled ? 1u : 0u;
		re->depthTest = (ds->compareFunc != 7u || ds->writeEnabled) ? 1u : 0u;
	}
}

static void
rencSetCull(id self, __unused SEL _cmd, uint64_t mode)
{
	STATE(self, struct renc)->cull = (uint32_t)mode;
}

static void
rencSetWinding(id self, __unused SEL _cmd, uint64_t w)
{
	STATE(self, struct renc)->front_cw = w == 0;
}

static void
rencIgnore(__unused id self, __unused SEL _cmd, __unused uint64_t a)
{
}

static void
rencAddDraw(id self, uint64_t type, uint64_t first, uint64_t count, uint64_t instances, uint64_t base, id ibuf, uint64_t ioff,
    uint32_t isize)
{
	struct renc * re = STATE(self, struct renc);
	struct op * op;
	struct draw * d;
	static const uint32_t prims[5] = { 9, 2, 3, 4, 6 };     /* point, line, line strip, triangle, triangle strip */

	if (re->pipeline == nil || type >= 5) {
		lavlog("a draw with no pipeline state, or of primitive type %llu", (unsigned long long)type);
		return;
	}
	op = cbAddOp(STATE(re->commandBuffer, struct cbstate));
	d = calloc(1, sizeof(*d));
	op->kind = OP_DRAW;
	op->draw = d;
	d->pipeline = [re->pipeline retain];
	d->target = [re->target retain];
	d->depthTarget = [re->depthTarget retain];
	d->depthTest = re->depthTest;
	d->depthWrite = re->depthWrite;
	d->depthFunc = re->depthFunc;
	for (int i = 1; i < 8; i++) {
		d->xtarget[i] = [re->xtarget[i] retain];
	}
	for (int i = 0; i < LAV5_MAX_BUFFERS; i++) {
		d->vbuf[i] = [re->vbuf[i] retain];
		d->voff[i] = re->voff[i];
		d->fbuf[i] = [re->fbuf[i] retain];
		d->foff[i] = re->foff[i];
		if (re->vbytes[i] != NULL) {
			d->vbytes[i] = malloc(re->vblen[i]);
			memcpy(d->vbytes[i], re->vbytes[i], re->vblen[i]);
			d->vblen[i] = re->vblen[i];
		}
		if (re->fbytes[i] != NULL) {
			d->fbytes[i] = malloc(re->fblen[i]);
			memcpy(d->fbytes[i], re->fbytes[i], re->fblen[i]);
			d->fblen[i] = re->fblen[i];
		}
	}
	d->prim = prims[type];
	d->ibuf = [ibuf retain];
	d->ioff = ioff;
	d->isize = isize;
	d->first = (uint32_t)first;
	d->count = (uint32_t)count;
	d->instances = (uint32_t)instances;
	d->base_instance = (uint32_t)base;
	memcpy(d->viewport, re->viewport, sizeof(d->viewport));
	memcpy(d->scissor, re->scissor, sizeof(d->scissor));
	d->cull = re->cull;
	d->front_cw = re->front_cw;
	for (int i = 0; i < 16; i++) {
		d->ftex[i] = [re->ftex[i] retain];
		d->fsamp[i] = [re->fsamp[i] retain];
	}
	memcpy(d->blend_color, re->blend_color, sizeof(d->blend_color));
}

static void
rencDraw(id self, __unused SEL _cmd, uint64_t type, uint64_t first, uint64_t count)
{
	rencAddDraw(self, type, first, count, 1, 0, nil, 0, 0);
}

static void
rencDrawInstanced(id self, __unused SEL _cmd, uint64_t type, uint64_t first, uint64_t count, uint64_t instances)
{
	rencAddDraw(self, type, first, count, instances, 0, nil, 0, 0);
}

static void
rencDrawBase(id self, __unused SEL _cmd, uint64_t type, uint64_t first, uint64_t count, uint64_t instances, uint64_t base)
{
	rencAddDraw(self, type, first, count, instances, base, nil, 0, 0);
}

static void
rencDrawIndexedBase(id self, __unused SEL _cmd, uint64_t type, uint64_t count, uint64_t itype, id ibuf, uint64_t ioff,
    uint64_t instances, int64_t basevertex, uint64_t base)
{
	/* the vertex offset (VFD_INDEX_OFFSET) is the base vertex */
	rencAddDraw(self, type, (uint32_t)basevertex, count, instances, base, ibuf, ioff, itype == 0 ? 1 : 2);
}

static void
rencDrawIndexed(id self, SEL cmd, uint64_t type, uint64_t count, uint64_t itype, id ibuf, uint64_t ioff)
{
	rencDrawIndexedBase(self, cmd, type, count, itype, ibuf, ioff, 1, 0, 0);
}

static void
rencDrawIndexedInst(id self, SEL cmd, uint64_t type, uint64_t count, uint64_t itype, id ibuf, uint64_t ioff, uint64_t instances)
{
	rencDrawIndexedBase(self, cmd, type, count, itype, ibuf, ioff, instances, 0, 0);
}

static void
rencEnd(id self, __unused SEL _cmd)
{
	STATE(self, struct renc)->ended = YES;
}

static id rencLabel(id self, __unused SEL _cmd) { return STATE(self, struct renc)->label; }

static void
rencSetLabel(id self, __unused SEL _cmd, id label)
{
	struct renc * re = STATE(self, struct renc);

	[re->label release];
	re->label = [label copy];
}

static uint8_t
clamp8(double v)
{
	return v <= 0 ? 0 : v >= 1 ? 255 : (uint8_t)(v * 255.0 + 0.5);
}

static uint16_t
f32ToF16(float f)
{
	uint32_t u;
	uint32_t sign, exp, mant;

	memcpy(&u, &f, 4);
	sign = (u >> 16) & 0x8000u;
	exp = (u >> 23) & 0xffu;
	mant = u & 0x7fffffu;
	if (exp == 255) {
		return (uint16_t)(sign | 0x7c00u | (mant ? 0x0200u : 0u));
	}
	if (exp > 142) {
		return (uint16_t)(sign | 0x7c00u);
	}
	if (exp < 113) {
		if (exp < 103) {
			return (uint16_t)sign;
		}
		mant |= 0x800000u;
		return (uint16_t)(sign | (mant >> (126 - exp)));
	}
	return (uint16_t)(sign | ((exp - 112) << 10) | (mant >> 13));
}

static void
fillRowFast32(uint8_t * dst, uint32_t px, size_t nbytes)
{
#if defined(__aarch64__)
	uint8_t * d = dst;
	size_t c128 = nbytes >> 7;
	if (c128 != 0) {
		__asm__ volatile(
		    "dup v0.4s, %w[p]\n"
		    "1:\n"
		    "stnp q0, q0, [%[d]]\n"
		    "stnp q0, q0, [%[d], #32]\n"
		    "stnp q0, q0, [%[d], #64]\n"
		    "stnp q0, q0, [%[d], #96]\n"
		    "add %[d], %[d], #128\n"
		    "subs %[c], %[c], #1\n"
		    "b.ne 1b\n"
		    : [d] "+r"(d), [c] "+r"(c128)
		    : [p] "r"(px)
		    : "v0", "cc", "memory");
		nbytes &= 127u;
	}
	if (nbytes != 0) {
		memset_pattern4(d, &px, nbytes);
	}
#else
	memset_pattern4(dst, &px, nbytes);
#endif
}

static BOOL
runClear(struct op * op)
{
	struct texstate * t = STATE(op->dst, struct texstate);
	uint32_t r = clamp8(op->clear[0]), g = clamp8(op->clear[1]), b = clamp8(op->clear[2]), a = clamp8(op->clear[3]);
	uint8_t * cpuBase = (uint8_t *)t->b.cpu;
	size_t rowPitch = t->pitch;
	BOOL locked = NO;

	if (t->zeroCopy) {
		if (IOSurfaceLock(t->surface, 0, NULL) != 0) {
			return NO;
		}
		cpuBase = IOSurfaceGetBaseAddress(t->surface);
		rowPitch = IOSurfaceGetBytesPerRow(t->surface);
		locked = YES;
	}
	if (t->bpp == 1) {
		uint8_t v = (uint8_t)(t->format == PF_STENCIL8 ? (uint32_t)op->clear[0] : (t->format == PF_A8 ? a : r));

		for (uint32_t y = 0; y < t->height; y++) {
			memset(cpuBase + (size_t)y * rowPitch, v, t->width);
		}
	} else if (t->bpp == 2) {
		uint16_t px = 0;

		if (t->format == PF_RG8) {
			px = (uint16_t)(r | (g << 8));
		} else if (t->format == PF_R16 || t->format == PF_R16_UNORM || t->format == PF_D16_UNORM) {
			double v = op->clear[0];
			px = (uint16_t)(v <= 0 ? 0 : v >= 1 ? 65535 : (uint32_t)(v * 65535.0 + 0.5));
		} else if (t->format == PF_R16F) {
			px = f32ToF16((float)op->clear[0]);
		} else if (t->format == PF_B5G6R5) {
			px = (uint16_t)(((b >> 3) & 0x1fu) | (((g >> 2) & 0x3fu) << 5) | (((r >> 3) & 0x1fu) << 11));
		} else if (t->format == PF_BGR5A1) {
			px = (uint16_t)(((b >> 3) & 0x1fu) | (((g >> 3) & 0x1fu) << 5) | (((r >> 3) & 0x1fu) << 10) | ((a >= 128 ? 1u : 0u) << 15));
		}
		for (uint32_t y = 0; y < t->height; y++) {
			uint16_t * row = (uint16_t *)(cpuBase + (size_t)y * rowPitch);

			for (uint32_t x = 0; x < t->width; x++) {
				row[x] = px;
			}
		}
	} else if (t->bpp == 4) {
		uint32_t px;
		size_t rowBytes = (size_t)t->width * 4;

		if (t->format == PF_R32F || t->format == PF_D32F || t->format == PF_D32F_S8) {
			float f = (float)op->clear[0];
			memcpy(&px, &f, 4);
		} else if (t->format == PF_D24_S8) {
			double v = op->clear[0];
			uint32_t d24 = v <= 0 ? 0u : v >= 1 ? 0xffffffu : (uint32_t)(v * 16777215.0 + 0.5);
			px = d24 & 0xffffffu;
		} else if (t->format == PF_R32_UINT) {
			px = (uint32_t)op->clear[0];
		} else if (t->format == PF_RG16_UNORM) {
			double v0 = op->clear[0], v1 = op->clear[1];
			uint16_t u0 = (uint16_t)(v0 <= 0 ? 0 : v0 >= 1 ? 65535 : (uint32_t)(v0 * 65535.0 + 0.5));
			uint16_t u1 = (uint16_t)(v1 <= 0 ? 0 : v1 >= 1 ? 65535 : (uint32_t)(v1 * 65535.0 + 0.5));
			px = (uint32_t)u0 | ((uint32_t)u1 << 16);
		} else if (t->format == PF_RG16F) {
			px = (uint32_t)f32ToF16((float)op->clear[0]) | ((uint32_t)f32ToF16((float)op->clear[1]) << 16);
		} else if (t->format == PF_RGB10A2 || t->format == PF_BGR10A2) {
			uint32_t c0 = (uint32_t)(op->clear[0] <= 0 ? 0 : op->clear[0] >= 1 ? 1023 : (uint32_t)(op->clear[0] * 1023.0 + 0.5));
			uint32_t c1 = (uint32_t)(op->clear[1] <= 0 ? 0 : op->clear[1] >= 1 ? 1023 : (uint32_t)(op->clear[1] * 1023.0 + 0.5));
			uint32_t c2 = (uint32_t)(op->clear[2] <= 0 ? 0 : op->clear[2] >= 1 ? 1023 : (uint32_t)(op->clear[2] * 1023.0 + 0.5));
			uint32_t ca = (uint32_t)(op->clear[3] <= 0 ? 0 : op->clear[3] >= 1 ? 3 : (uint32_t)(op->clear[3] * 3.0 + 0.5));
			px = (t->format == PF_BGR10A2) ?
			    (c2 | (c1 << 10) | (c0 << 20) | (ca << 30)) : (c0 | (c1 << 10) | (c2 << 20) | (ca << 30));
		} else {
			px = (t->format == PF_BGRA8 || t->format == PF_BGRA8_SRGB) ?
			    (b | g << 8 | r << 16 | a << 24) : (r | g << 8 | b << 16 | a << 24);
		}
		if (t->height >= 64 && (size_t)t->height * rowBytes >= 131072) {
			const size_t nthr = 4;
			uint32_t rows = t->height;
			dispatch_apply(nthr, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^(size_t band) {
				uint32_t y0 = (uint32_t)((rows * band) / nthr);
				uint32_t y1 = (uint32_t)((rows * (band + 1)) / nthr);
				if (rowPitch == rowBytes) {
					fillRowFast32(cpuBase + (size_t)y0 * rowPitch, px, (size_t)(y1 - y0) * rowBytes);
				} else {
					for (uint32_t y = y0; y < y1; y++) {
						fillRowFast32(cpuBase + (size_t)y * rowPitch, px, rowBytes);
					}
				}
			});
		} else {
			for (uint32_t y = 0; y < t->height; y++) {
				fillRowFast32(cpuBase + (size_t)y * rowPitch, px, rowBytes);
			}
		}
	} else if (t->bpp == 8) {
		uint64_t px = 0;
		size_t rowBytes = (size_t)t->width * 8;

		if (t->format == PF_RG32F) {
			float f[2] = { (float)op->clear[0], (float)op->clear[1] };
			memcpy(&px, f, 8);
		} else {
			uint16_t h[4] = { f32ToF16((float)op->clear[0]), f32ToF16((float)op->clear[1]),
			    f32ToF16((float)op->clear[2]), f32ToF16((float)op->clear[3]) };
			memcpy(&px, h, 8);
		}
		for (uint32_t y = 0; y < t->height; y++) {
			memset_pattern8(cpuBase + (size_t)y * rowPitch, &px, rowBytes);
		}
	}
	if (locked) {
		IOSurfaceUnlock(t->surface, 0, NULL);
		lavSurfaceSync(t->surfaceId, 1);
		t->lastSeed = IOSurfaceGetSeed(t->surface);
		t->seedValid = YES;
	}
	return YES;
}

static BOOL
runCopyTex(struct op * op)
{
	struct copytex * ct = op->copytex;
	struct texstate * s, * d;
	const uint8_t * sBase;
	uint8_t * dBase;
	size_t sPitch, dPitch;
	BOOL sLocked = NO, dLocked = NO;

	if (ct == NULL || ct->src == nil || ct->dst == nil) {
		return YES;
	}
	if (object_getClass(ct->src) != gTextureClass || object_getClass(ct->dst) != gTextureClass) {
		return YES;
	}
	s = STATE(ct->src, struct texstate);
	d = STATE(ct->dst, struct texstate);
	if (ct->slevel != 0 || ct->dlevel != 0) {
		return YES;
	}
	if (s->bpp != d->bpp || ct->sx + ct->w > s->width || ct->sy + ct->h > s->height ||
	    ct->dx + ct->w > d->width || ct->dy + ct->h > d->height) {
		lavlog("copyFromTexture: bounds/bpp mismatch (%ux%u bpp %u -> %ux%u bpp %u)",
		    s->width, s->height, s->bpp, d->width, d->height, d->bpp);
		return NO;
	}
	surfacePullIfDirty(s);
	sBase = (const uint8_t *)s->b.cpu;
	sPitch = s->pitch;
	dBase = (uint8_t *)d->b.cpu;
	dPitch = d->pitch;
	if (s->zeroCopy) {
		lavSurfaceSync(s->surfaceId, 1);
		if (IOSurfaceLock(s->surface, kIOSurfaceLockReadOnly, NULL) != 0) {
			return NO;
		}
		sBase = (const uint8_t *)IOSurfaceGetBaseAddress(s->surface);
		sPitch = IOSurfaceGetBytesPerRow(s->surface);
		sLocked = YES;
	}
	if (d->zeroCopy) {
		if (IOSurfaceLock(d->surface, 0, NULL) != 0) {
			if (sLocked) IOSurfaceUnlock(s->surface, kIOSurfaceLockReadOnly, NULL);
			return NO;
		}
		dBase = (uint8_t *)IOSurfaceGetBaseAddress(d->surface);
		dPitch = IOSurfaceGetBytesPerRow(d->surface);
		dLocked = YES;
	}
	{
		size_t rowBytes = (size_t)ct->w * s->bpp;
		if (ct->h >= 64 && ct->h * rowBytes >= 131072) {
			const size_t nthr = 4;
			uint64_t rows = ct->h;
			dispatch_apply(nthr, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^(size_t band) {
				uint64_t y0 = (rows * band) / nthr;
				uint64_t y1 = (rows * (band + 1)) / nthr;
				for (uint64_t y = y0; y < y1; y++) {
					copyRowFast(dBase + (ct->dy + y) * dPitch + ct->dx * d->bpp,
					    sBase + (ct->sy + y) * sPitch + ct->sx * s->bpp, rowBytes);
				}
			});
		} else {
			for (uint64_t y = 0; y < ct->h; y++) {
				copyRowFast(dBase + (ct->dy + y) * dPitch + ct->dx * d->bpp,
				    sBase + (ct->sy + y) * sPitch + ct->sx * s->bpp, rowBytes);
			}
		}
	}
	if (dLocked) {
		IOSurfaceUnlock(d->surface, 0, NULL);
		lavSurfaceSync(d->surfaceId, 1);
		d->lastSeed = IOSurfaceGetSeed(d->surface);
		d->seedValid = YES;
	}
	if (sLocked) {
		IOSurfaceUnlock(s->surface, kIOSurfaceLockReadOnly, NULL);
	}
	return YES;
}

static BOOL
pipeEnsureBaseLocked(struct rpipe * rp)
{
	struct fnstate * vs, * fs;
	struct lav5_stage nvs, nfs;
	struct lav5_link nlink;
	struct lbuf vc = { 0 }, fc = { 0 };
	char why[256] = "";
	int ok;

	if (!rp->fs_deferred) {
		return YES;
	}
	vs = STATE(rp->vfn, struct fnstate);
	fs = STATE(rp->ffn, struct fnstate);
	memset(&nvs, 0, sizeof(nvs));
	memset(&nfs, 0, sizeof(nfs));
	memset(&nlink, 0, sizeof(nlink));
	pthread_mutex_lock(&gCCLock);
	ok = pipeCacheLoadSpec(vs, fs, NULL, 0, &nvs, &nfs, &nlink, rp->spec_bufs, &rp->spec_nbufs);
	if (!ok) {
		ok = lavcc_compile_program(STATE(vs->library, struct libstate)->lib, [vs->name UTF8String], vs->fcs, vs->nfcs,
		    STATE(fs->library, struct libstate)->lib, [fs->name UTF8String], fs->fcs, fs->nfcs,
		    &nvs, &nfs, &nlink, why, sizeof(why));
		if (ok) {
			pipeCacheStoreSpec(vs, fs, NULL, 0, &nvs, &nfs, &nlink, rp->spec_bufs, rp->spec_nbufs);
		}
	}
	pthread_mutex_unlock(&gCCLock);
	if (!ok) {
		lavlog("deferred base compile %s + %s failed: %s", [vs->name UTF8String], [fs->name UTF8String], why);
		return NO;
	}
	if (!codeBufLocked(&vc, &nvs.k) || !codeBufLocked(&fc, &nfs.k)) {
		if (vc.handle != 0) lavBufFree(&vc);
		if (fc.handle != 0) lavBufFree(&fc);
		lavcc_stage_free(&nvs);
		lavcc_stage_free(&nfs);
		return NO;
	}
	if (rp->vcode.handle != 0) lavBufFree(&rp->vcode);
	if (rp->fcode.handle != 0) lavBufFree(&rp->fcode);
	lavcc_stage_free(&rp->vs);
	lavcc_stage_free(&rp->fs);
	rp->vs = nvs;
	rp->fs = nfs;
	rp->link = nlink;
	rp->vcode = vc;
	rp->fcode = fc;
	rp->fs_deferred = NO;
	lavlog("deferred base compiled %s + %s: %u+%u words", [vs->name UTF8String], [fs->name UTF8String],
	    rp->vs.k.nwords, rp->fs.k.nwords);
	return YES;
}

static struct rpipe_spec *
pipeSelectSpec(struct rpipe * rp, const struct lav5_binding * fs_buf)
{
	static uint32_t diagLog;
	uint8_t keys[LAVCC_MAX_UBER_BUFS][LAVCC_UBER_BUF_CAP];
	struct lavcc_uber_val uvals[LAVCC_MAX_UBER_BUFS];
	uint32_t nuvals = 0;
	struct fnstate * vs, * fs;
	struct lav5_stage svs, sfs;
	struct lav5_link slink;
	struct lbuf vc = { 0 }, fc = { 0 };
	struct rpipe_spec * sp;
	uint64_t h;
	char why[256] = "";
	int ok;

	if (rp->spec_nbufs == 0 || rp->spec_nbufs > LAVCC_MAX_UBER_BUFS) {
		return NULL;
	}
	uint32_t nbound = 0;
	for (uint32_t k = 0; k < rp->spec_nbufs; k++) {
		const struct lavcc_uber_buf * ub = &rp->spec_bufs[k];
		const struct lav5_binding * b;
		uint32_t clen;

		if (ub->binding >= LAV5_MAX_BUFFERS || ub->len == 0 || ub->len > LAVCC_UBER_BUF_CAP) {
			continue;
		}
		b = &fs_buf[ub->binding];
		if (b->cpu != NULL && b->bytes > 0) {
			clen = ub->len;
			if (b->bytes < clen) {
				clen = (uint32_t)b->bytes;
			}
			for (uint32_t i = 0; i < clen; i++) {
				keys[nuvals][i] = ub->mask[i] ? ((const uint8_t *)b->cpu)[i] : 0;
			}
			nbound++;
		} else {
			/* Unbound UBO reads zeros from hole_gpu on the GPU; fold as zero so dead branches collapse. */
			clen = ub->len;
			memset(keys[nuvals], 0, clen);
		}
		uvals[nuvals].binding = ub->binding;
		uvals[nuvals].len = clen;
		uvals[nuvals].bytes = keys[nuvals];
		uvals[nuvals].fold = ub->mask;
		nuvals++;
	}
	if (nuvals == 0 || nbound == 0) {
		return NULL;
	}
	vs = STATE(rp->vfn, struct fnstate);
	fs = STATE(rp->ffn, struct fnstate);
	h = pipeKeyHash(vs, fs, uvals, nuvals);
	for (uint32_t i = 0; i < gSpecCount; i++) {
		if (gSpecCache[i].hash == h && gSpecCache[i].nbufs == nuvals) {
			BOOL match = YES;
			for (uint32_t k = 0; k < nuvals; k++) {
				if (gSpecCache[i].bindings[k] != uvals[k].binding || gSpecCache[i].lens[k] != uvals[k].len ||
				    memcmp(gSpecCache[i].keys[k], keys[k], uvals[k].len) != 0) {
					match = NO;
					break;
				}
			}
			if (match) {
				return gSpecCache[i].failed ? NULL : &gSpecCache[i];
			}
		}
	}
	if (gSpecCount >= RPIPE_GLOBAL_SPECS) {
		return NULL;
	}
	if (diagLog < 8) {
		char binfo[220] = "", sinfo[160] = "";
		size_t bp = 0, sp2 = 0;

		for (uint32_t i = 0; i < LAV5_MAX_BUFFERS && bp + 20 < sizeof(binfo); i++) {
			if (fs_buf[i].cpu != NULL) {
				bp += (size_t)snprintf(binfo + bp, sizeof(binfo) - bp, "%sb%u:%lluB",
				    bp ? " " : "", i, (unsigned long long)fs_buf[i].bytes);
			}
		}
		for (uint32_t k = 0; k < nuvals && sp2 + 32 < sizeof(sinfo); k++) {
			sp2 += (size_t)snprintf(sinfo + sp2, sizeof(sinfo) - sp2, "%sb%u:%uB[",
			    sp2 ? " " : "", uvals[k].binding, uvals[k].len);
			for (uint32_t j = 0; j < uvals[k].len && j < 8 && sp2 + 4 < sizeof(sinfo); j++) {
				sp2 += (size_t)snprintf(sinfo + sp2, sizeof(sinfo) - sp2, "%02x", keys[k][j]);
			}
			if (sp2 + 2 < sizeof(sinfo)) {
				sinfo[sp2++] = ']';
				sinfo[sp2] = 0;
			}
		}
		lavlog("spec try %s[%u]: bound=[%s] fold=[%s]", [fs->name UTF8String], gSpecCount, binfo, sinfo);
		diagLog++;
	}
	memset(&svs, 0, sizeof(svs));
	memset(&sfs, 0, sizeof(sfs));
	memset(&slink, 0, sizeof(slink));
	pthread_mutex_lock(&gCCLock);
	ok = pipeCacheLoadSpec(vs, fs, uvals, nuvals, &svs, &sfs, &slink, NULL, NULL);
	if (!ok) {
		ok = lavcc_compile_program_spec(STATE(vs->library, struct libstate)->lib, [vs->name UTF8String], vs->fcs, vs->nfcs,
		    STATE(fs->library, struct libstate)->lib, [fs->name UTF8String], fs->fcs, fs->nfcs,
		    uvals, nuvals, &svs, &sfs, &slink, why, sizeof(why));
		if (ok) {
			pipeCacheStoreSpec(vs, fs, uvals, nuvals, &svs, &sfs, &slink, NULL, 0);
		}
	}
	pthread_mutex_unlock(&gCCLock);
	sp = &gSpecCache[gSpecCount++];
	memset(sp, 0, sizeof(*sp));
	sp->hash = h;
	sp->nbufs = nuvals;
	for (uint32_t k = 0; k < nuvals; k++) {
		sp->bindings[k] = uvals[k].binding;
		sp->lens[k] = uvals[k].len;
		memcpy(sp->keys[k], keys[k], uvals[k].len);
	}
	if (!ok) {
		sp->failed = YES;
		lavlog("specialize %s + %s failed: %s", [vs->name UTF8String], [fs->name UTF8String], why);
		return NULL;
	}
	if (sfs.k.nwords >= 4096) {
		sp->failed = YES;
		lavlog("specialized %s[%u]: still %u words (base %u, %u bufs) -> rejected, using base",
		    [fs->name UTF8String], gSpecCount - 1, sfs.k.nwords, rp->fs.k.nwords, nuvals);
		lavcc_stage_free(&svs);
		lavcc_stage_free(&sfs);
		return NULL;
	}
	if (!codeBufLocked(&vc, &svs.k) || !codeBufLocked(&fc, &sfs.k)) {
		if (vc.handle != 0) lavBufFree(&vc);
		if (fc.handle != 0) lavBufFree(&fc);
		lavcc_stage_free(&svs);
		lavcc_stage_free(&sfs);
		sp->failed = YES;
		return NULL;
	}
	sp->vs = svs;
	sp->fs = sfs;
	sp->link = slink;
	sp->vcode = vc;
	sp->fcode = fc;
	lavlog("specialized %s[%u]: %u+%u words (base %u, %u bufs)", [fs->name UTF8String], gSpecCount - 1,
	    sp->vs.k.nwords, sp->fs.k.nwords, rp->fs.k.nwords, nuvals);
	return sp;
}

static BOOL
bindStage(struct lav5_binding * out, struct lav5_vbuf * vb, id * bufs, uint64_t * offs, uint8_t ** bytes, uint32_t * blen,
    const uint32_t * stride, size_t * boff, const char * name)
{
	for (int i = 0; i < LAV5_MAX_BUFFERS; i++) {
		if (bufs[i] != nil) {
			struct bufstate * b = STATE(bufs[i], struct bufstate);

			if (offs[i] > b->b.len) {
				lavlog("draw of %s: the offset of buffer %d is past its end", name, i);
				return NO;
			}
			out[i].gpu = b->b.gpu + offs[i];
			out[i].cpu = (uint8_t *)b->b.cpu + offs[i];
			out[i].bytes = b->b.len - offs[i];
		} else if (bytes[i] != NULL) {
			uint32_t len = (blen[i] + 15) & ~15u;

			if (*boff + len > gBytes.len) {
				lavlog("draw of %s: too many setBytes", name);
				return NO;
			}
			memset((uint8_t *)gBytes.cpu + *boff, 0, len);
			memcpy((uint8_t *)gBytes.cpu + *boff, bytes[i], blen[i]);
			out[i].gpu = gBytes.gpu + *boff;
			out[i].cpu = (uint8_t *)gBytes.cpu + *boff;
			out[i].bytes = len;
			*boff += len;
		}
		if (vb != NULL) {
			vb[i].gpu = out[i].gpu;
			vb[i].bytes = out[i].bytes;
			vb[i].stride = stride[i];
		}
	}
	return YES;
}

static struct lbuf gPvt[2];     /* private memory of the vertex and the fragment stage, grown on demand */

#define DRAW_BATCH_RESERVE_EPILOGUE 24u
#define DRAW_BATCH_MAX_RT 32u

struct draw_batch {
	uint32_t words[STREAM_WORDS];
	size_t len;
	size_t boff;
	uint32_t draws;
	uint32_t total_draws;
	uint32_t total_submits;
	uint64_t written_rt[DRAW_BATCH_MAX_RT];
	uint32_t nwritten;
	uint64_t last_rt_gpu;
	uint64_t last_depth_gpu;
	BOOL used_depth;
	uint32_t last_rt_w, last_rt_h, last_rt_pitch, last_rt_fmt, last_nrt;
	uint64_t last_vs_code, last_fs_code;
	float last_vp[6];
	BOOL last_vp_valid;
	struct lav5_render r;
};

static struct draw_batch gDrawBatch; /* protected by gGPULock */

static void
drawBatchReset(struct draw_batch * b)
{
	b->len = 0;
	b->boff = 0;
	b->draws = 0;
	b->nwritten = 0;
	b->last_rt_gpu = 0;
	b->last_depth_gpu = 0;
	b->used_depth = NO;
	b->last_nrt = 0;
	b->last_vs_code = 0;
	b->last_fs_code = 0;
	b->last_vp_valid = NO;
}

static void
drawBatchBeginCB(void)
{
	drawBatchReset(&gDrawBatch);
	gDrawBatch.total_draws = 0;
	gDrawBatch.total_submits = 0;
}

static void
drawBatchStats(uint32_t * draws, uint32_t * submits)
{
	if (draws != NULL) *draws = gDrawBatch.total_draws;
	if (submits != NULL) *submits = gDrawBatch.total_submits;
}

static BOOL
drawBatchFlushImpl(struct draw_batch * b)
{
	size_t ep;
	BOOL ok;

	if (b->len == 0) {
		return YES;
	}
	ep = lav5_emit_render_epilogue_ex(b->words + b->len, gMaxSubmitWords - b->len, gStream.gpu + SCRATCH_OFFSET + 64, b->used_depth ? 1 : 0);
	if (ep == 0) {
		lavlog("draw batch epilogue overflow (len %zu)", b->len);
		drawBatchReset(b);
		return NO;
	}
	ok = lavSubmitCB(b->words, b->len + ep);
	if (ok && gLastWasAsync) {
		lavBytesRetire(gLastSeq);       /* x00qd: the next batch fills the next setBytes buffer */
	}
	b->total_submits++;
	if (!ok) {
		lavlog("draw batch (%u draws, %zu words) FAILED", b->draws, b->len + ep);
	}
	drawBatchReset(b);
	return ok;
}

static BOOL
drawBatchFlush(void)
{
	return drawBatchFlushImpl(&gDrawBatch);
}

static BOOL
drawBatchHasWrittenRT(const struct draw_batch * b, uint64_t gpu)
{
	if (gpu == 0) {
		return NO;
	}
	for (uint32_t i = 0; i < b->nwritten; i++) {
		if (b->written_rt[i] == gpu) {
			return YES;
		}
	}
	return NO;
}

static void
drawBatchMarkRT(struct draw_batch * b, uint64_t gpu)
{
	if (gpu == 0 || drawBatchHasWrittenRT(b, gpu)) {
		return;
	}
	if (b->nwritten < DRAW_BATCH_MAX_RT) {
		b->written_rt[b->nwritten++] = gpu;
	}
}

#include "lav_clear_lib.h"

static struct {
	int state;                              /* 0: uninit, 1: ready, -1: failed */
	struct lav5_stage vs, fs;
	struct lav5_link link;
	struct lbuf vcode, fcode;
} gClearProg;

static BOOL
ensureClearProgLocked(void)
{
	struct lavcc_lib * lib;
	char why[256] = "";
	int ok;

	if (gClearProg.state != 0) {
		return gClearProg.state > 0;
	}
	pthread_mutex_lock(&gCCLock);
	lib = lavcc_open(gLavClearMetallib, sizeof(gLavClearMetallib), why, sizeof(why));
	if (lib == NULL) {
		pthread_mutex_unlock(&gCCLock);
		lavlog("GPU clear shader open failed: %s", why);
		gClearProg.state = -1;
		return NO;
	}
	ok = lavcc_compile_program(lib, "ssbo_vs", NULL, 0, lib, "tri_fs", NULL, 0,
	    &gClearProg.vs, &gClearProg.fs, &gClearProg.link, why, sizeof(why));
	lavcc_close(lib);
	pthread_mutex_unlock(&gCCLock);
	if (!ok) {
		lavlog("GPU clear shader compile failed: %s", why);
		gClearProg.state = -1;
		return NO;
	}
	if (!codeBufLocked(&gClearProg.vcode, &gClearProg.vs.k) ||
	    !codeBufLocked(&gClearProg.fcode, &gClearProg.fs.k)) {
		if (gClearProg.vcode.handle != 0) lavBufFree(&gClearProg.vcode);
		if (gClearProg.fcode.handle != 0) lavBufFree(&gClearProg.fcode);
		lavcc_stage_free(&gClearProg.vs);
		lavcc_stage_free(&gClearProg.fs);
		gClearProg.state = -1;
		return NO;
	}
	gClearProg.state = 1;
	lavlog("GPU hardware clear ready (ssbo_vs %u + tri_fs %u words)",
	    gClearProg.vs.k.nwords, gClearProg.fs.k.nwords);
	return YES;
}

static BOOL
drawBatchTryClear(struct op * op)
{
	struct draw_batch * b = &gDrawBatch;
	struct texstate * t;
	struct lav5_render * r = &b->r;
	uint32_t fmt;
	size_t voff, n, saved_boff;
	const char * why = NULL;
	BOOL need_barrier;
	float verts[6][4];

	if (op->dst == nil) {
		return NO;
	}
	t = STATE(op->dst, struct texstate);
	if (t->b.gpu == 0 || (t->b.gpu & 63u) != 0 || (t->pitch & 63u) != 0 ||
	    t->width == 0 || t->height == 0 || t->format == PF_R32_UINT || mtlFmtIsDepthStencil(t->format)) {
		return NO;
	}
	fmt = lavFmtFromMetal(t->format, NULL);
	if (fmt == 0xffu) {
		return NO;
	}
	if (!ensureClearProgLocked()) {
		return NO;
	}
	if (gBytes.handle == 0 && !lavBufNew(1048576, &gBytes)) {
		return NO;
	}
	if (b->len > 0 && (b->boff + 256u > gBytes.len || b->len + 400u + DRAW_BATCH_RESERVE_EPILOGUE > gMaxSubmitWords)) {
		if (!drawBatchFlushImpl(b)) {
			return NO;
		}
	}
retry:;
	saved_boff = b->boff;
	voff = (b->boff + 63u) & ~(size_t)63u;
	if (voff + sizeof(verts) > gBytes.len) {
		if (b->len > 0) {
			b->boff = saved_boff;
			if (!drawBatchFlushImpl(b)) {
				return NO;
			}
			goto retry;
		}
		return NO;
	}
	verts[0][0] = -1.0f; verts[0][1] = -1.0f; verts[0][2] = 0.0f; verts[0][3] = 0.0f;
	verts[1][0] =  3.0f; verts[1][1] = -1.0f; verts[1][2] = 0.0f; verts[1][3] = 0.0f;
	verts[2][0] = -1.0f; verts[2][1] =  3.0f; verts[2][2] = 0.0f; verts[2][3] = 0.0f;
	for (int k = 3; k < 6; k++) {
		verts[k][0] = (float)op->clear[0];
		verts[k][1] = (float)op->clear[1];
		verts[k][2] = (float)op->clear[2];
		verts[k][3] = (float)op->clear[3];
	}
	memcpy((uint8_t *)gBytes.cpu + voff, verts, sizeof(verts));
	b->boff = voff + sizeof(verts);

	memset(r, 0, sizeof(*r));
	r->vs = &gClearProg.vs;
	r->fs = &gClearProg.fs;
	r->link = &gClearProg.link;
	r->vs_code = gClearProg.vcode.gpu;
	r->fs_code = gClearProg.fcode.gpu;
	r->vs_buf[0].gpu = gBytes.gpu + voff;
	r->vs_buf[0].cpu = (uint8_t *)gBytes.cpu + voff;
	r->vs_buf[0].bytes = sizeof(verts);
	r->rt_gpu = t->b.gpu;
	r->rt_width = t->width;
	r->rt_height = t->height;
	r->rt_pitch = t->pitch;
	r->rt_format = fmt;
	r->nrt = 1;
	r->rt[0] = (struct lav5_rt){ r->rt_gpu, r->rt_pitch, r->rt_format, 1 };
	r->prim = 4;                            /* DI_PT_TRILIST */
	r->first = 0;
	r->count = 3;
	r->instances = 1;
	r->viewport[0] = 0.0f;
	r->viewport[1] = 0.0f;
	r->viewport[2] = (float)t->width;
	r->viewport[3] = (float)t->height;
	r->viewport[4] = 0.0f;
	r->viewport[5] = 1.0f;
	r->scissor[0] = 0;
	r->scissor[1] = 0;
	r->scissor[2] = t->width;
	r->scissor[3] = t->height;
	r->cull = 0;
	r->front_cw = 0;
	r->blend.enable = 0;
	r->blend.writemask = 0xf;
	r->flush_gpu = gStream.gpu + SCRATCH_OFFSET + 64;
	r->hole_gpu = gStream.gpu + 0x9000u;

	need_barrier = (b->len > 0 && drawBatchHasWrittenRT(b, r->rt_gpu));
	{
		BOOL same_rt = (b->len > 0 && !need_barrier && b->last_nrt == 1 &&
		    r->rt_gpu == b->last_rt_gpu && b->last_depth_gpu == 0 && r->rt_width == b->last_rt_w &&
		    r->rt_height == b->last_rt_h && r->rt_pitch == b->last_rt_pitch &&
		    r->rt_format == b->last_rt_fmt);
		BOOL same_vp = (b->len > 0 && !need_barrier && b->last_vp_valid &&
		    memcmp(r->viewport, b->last_vp, sizeof(b->last_vp)) == 0);
		BOOL same_prog = (same_rt && r->vs_code == b->last_vs_code && r->fs_code == b->last_fs_code);

		r->batch_flags = LAV5_BATCH_NO_EPILOGUE | (b->len > 0 ? LAV5_BATCH_NO_PROLOGUE : 0u) |
		    (need_barrier ? LAV5_BATCH_FB_BARRIER : 0u) |
		    (same_rt ? LAV5_BATCH_SAME_RT : 0u) |
		    (same_vp ? LAV5_BATCH_SAME_VP : 0u) |
		    (same_prog ? LAV5_BATCH_SAME_PROG : 0u);
	}
	n = lav5_build_render(b->words + b->len, gMaxSubmitWords - b->len - DRAW_BATCH_RESERVE_EPILOGUE, r, &why);
	if (n == 0) {
		if (b->len > 0) {
			b->boff = saved_boff;
			if (!drawBatchFlushImpl(b)) {
				return NO;
			}
			goto retry;
		}
		b->boff = saved_boff;
		lavlog("GPU clear refused (%ux%u fmt %u): %s", t->width, t->height, t->format, why ? why : "?");
		return NO;
	}
	b->len += n;
	b->draws++;
	b->total_draws++;
	b->last_rt_gpu = r->rt_gpu;
	b->last_depth_gpu = 0;
	b->last_rt_w = r->rt_width;
	b->last_rt_h = r->rt_height;
	b->last_rt_pitch = r->rt_pitch;
	b->last_rt_fmt = r->rt_format;
	b->last_nrt = 1;
	b->last_vs_code = r->vs_code;
	b->last_fs_code = r->fs_code;
	memcpy(b->last_vp, r->viewport, sizeof(b->last_vp));
	b->last_vp_valid = YES;
	drawBatchMarkRT(b, r->rt_gpu);
	return YES;
}

static BOOL
drawBatchAdd(struct op * op)
{
	struct draw_batch * b = &gDrawBatch;
	struct draw * d = op->draw;
	struct rpipe * rp = STATE(d->pipeline, struct rpipe);
	struct texstate * t = STATE(d->target, struct texstate);
	struct lav5_render * r = &b->r;
	const char * why = NULL;
	size_t n, saved_boff;
	BOOL need_barrier = NO;
	const char * name = rp->vs.k.name[0] ? rp->vs.k.name : "(render)";

	if (d->count == 0 || d->instances == 0) {
		return YES;
	}
	if (gBytes.handle == 0 && !lavBufNew(1048576, &gBytes)) {
		return NO;
	}
	/* Flush first if gBytes scratch is running low or PM4 batch buffer is nearly full. */
	if (b->len > 0 && (b->boff + 8192u > gBytes.len || b->len + 400u + DRAW_BATCH_RESERVE_EPILOGUE > gMaxSubmitWords)) {
		if (!drawBatchFlushImpl(b)) {
			return NO;
		}
	}
retry:;
	memset(r, 0, sizeof(*r));
	saved_boff = b->boff;
	if (!bindStage(r->vs_buf, r->vbuf, d->vbuf, d->voff, d->vbytes, d->vblen, rp->stride, &b->boff, name) ||
	    !bindStage(r->fs_buf, NULL, d->fbuf, d->foff, d->fbytes, d->fblen, NULL, &b->boff, name)) {
		if (b->len > 0) {
			b->boff = saved_boff;
			if (!drawBatchFlushImpl(b)) {
				return NO;
			}
			goto retry;
		}
		return NO;
	}
	{
		struct rpipe_spec * sp = pipeSelectSpec(rp, r->fs_buf);

		if (sp != NULL) {
			r->vs = &sp->vs;
			r->fs = &sp->fs;
			r->link = &sp->link;
			r->vs_code = sp->vcode.gpu;
			r->fs_code = sp->fcode.gpu;
		} else {
			if (rp->fs_deferred && !pipeEnsureBaseLocked(rp)) {
				return NO;
			}
			r->vs = &rp->vs;
			r->fs = &rp->fs;
			r->link = &rp->link;
			r->vs_code = rp->vcode.gpu;
			r->fs_code = rp->fcode.gpu;
		}
	}
	for (int i = 0; i < 2; i++) {
		const struct lav5_stage * st = i == 0 ? r->vs : r->fs;
		uint32_t bytes = lav5_pvtmem_bytes(st);

		if (bytes == 0) {
			continue;
		}
		if (bytes > gPvt[i].len) {
			struct lbuf nb;

			if (!lavBufNew(bytes, &nb)) {
				lavlog("draw of %s: no memory for %u bytes of private memory", name, bytes);
				return NO;
			}
			if (gPvt[i].handle != 0) {
				if (b->len > 0 && !drawBatchFlushImpl(b)) {
					lavBufFree(&nb);
					return NO;
				}
				lavBufFree(&gPvt[i]);
			}
			gPvt[i] = nb;
		}
		if (i == 0) {
			r->vs_pvt_gpu = gPvt[i].gpu;
		} else {
			r->fs_pvt_gpu = gPvt[i].gpu;
		}
	}
	if (t->zeroCopy) {
		surfacePullIfDirty(t);
	}
	r->rt_gpu = t->b.gpu;
	r->rt_width = t->width;
	r->rt_height = t->height;
	r->rt_pitch = t->pitch;
	r->rt_format = lavFmtFromMetal(t->format, NULL);
	r->nattr = rp->nattr;
	memcpy(r->attr, rp->attr, sizeof(r->attr));
	r->prim = d->prim;
	r->first = d->first;
	r->count = d->count;
	r->instances = d->instances;
	r->base_instance = d->base_instance;
	if (d->isize != 0 && d->ibuf != nil) {
		struct bufstate * ib = STATE(d->ibuf, struct bufstate);

		if (d->ioff >= ib->b.len) {
			lavlog("indexed draw: the index buffer offset is past its end");
			return NO;
		}
		r->index_gpu = ib->b.gpu + d->ioff;
		r->index_size = d->isize;
		r->index_max = (uint32_t)((ib->b.len - d->ioff) / (d->isize == 1 ? 2 : 4));
	}
	memcpy(r->viewport, d->viewport, sizeof(r->viewport));
	memcpy(r->scissor, d->scissor, sizeof(r->scissor));
	r->cull = d->cull;
	r->front_cw = d->front_cw;
	r->blend = rp->blend[0];
	r->nrt = 1;
	for (int i = 1; i < 8; i++) {
		r->blend_x[i] = rp->blend[i];
		if (d->xtarget[i] != nil) {
			struct texstate * xt = STATE(d->xtarget[i], struct texstate);

			r->rt[i] = (struct lav5_rt){ xt->b.gpu, xt->pitch, lavFmtFromMetal(xt->format, NULL), 1 };
			r->nrt = i + 1;
		}
	}
	r->rt[0] = (struct lav5_rt){ r->rt_gpu, r->rt_pitch, r->rt_format, 1 };
	if (d->depthTarget != nil) {
		struct texstate * dt = STATE(d->depthTarget, struct texstate);
		uint32_t dfmt = a5xxDepthFmtFromMetal(dt->format);

		if (dfmt != 0 && dt->b.gpu != 0) {
			r->depth_gpu = dt->b.gpu;
			r->depth_pitch = dt->pitch;
			r->depth_format = dfmt;
			r->depth_test = d->depthTest;
			r->depth_write = d->depthWrite;
			r->depth_func = d->depthFunc;
		}
	}
	memcpy(r->blend_color, d->blend_color, sizeof(r->blend_color));
	need_barrier = (b->len > 0 && r->fs->fb_read != 0);
	for (int i = 0; i < 16; i++) {
		if (d->ftex[i] != nil) {
			struct texstate * ts = STATE(d->ftex[i], struct texstate);
			uint32_t tf = lavFmtFromMetal(ts->format, NULL);

			surfacePullIfDirty(ts);
			if (b->len > 0 && drawBatchHasWrittenRT(b, ts->b.gpu)) {
				need_barrier = YES;
			}
			r->tex[i] = (struct lav5_tex){ ts->b.gpu, ts->width, ts->height, ts->pitch,
			    (ts->format == PF_BGRA8 || ts->format == PF_BGRA8_SRGB) ? 1u : 0u, 1u, tf + 1u };
		}
		if (d->fsamp[i] != nil) {
			r->samp[i] = *STATE(d->fsamp[i], struct lav5_samp);
		} else if (r->fs->inline_samp[i].valid) {
			r->samp[i] = r->fs->inline_samp[i];
		}
	}
	/* Framebuffer fetch slots (lowerFbRead): bind the pass's colour attachment n at slot i when fb_target[i] == n + 1. */
	for (int i = 0; i < LAV5_MAX_TEX; i++) {
		uint8_t fbt = r->fs->fb_target[i];
		if (fbt == 0) {
			continue;
		}
		uint32_t att = (uint32_t)fbt - 1u;
		id srcTex = (att == 0) ? d->target : (att < 8 ? d->xtarget[att] : nil);
		if (srcTex != nil) {
			struct texstate * ts = STATE(srcTex, struct texstate);
			uint32_t tf = lavFmtFromMetal(ts->format, NULL);

			if (b->len > 0 && drawBatchHasWrittenRT(b, ts->b.gpu)) {
				need_barrier = YES;
			}
			r->tex[i] = (struct lav5_tex){ ts->b.gpu, ts->width, ts->height, ts->pitch,
			    (ts->format == PF_BGRA8 || ts->format == PF_BGRA8_SRGB) ? 1u : 0u, 1u, tf + 1u };
		}
	}
	r->flush_gpu = gStream.gpu + SCRATCH_OFFSET + 64;
	r->hole_gpu = gStream.gpu + 0x9000u;
	{
		BOOL same_rt = (b->len > 0 && !need_barrier && r->nrt == 1 && b->last_nrt == 1 &&
		    r->rt_gpu == b->last_rt_gpu && r->depth_gpu == b->last_depth_gpu &&
		    r->rt_width == b->last_rt_w && r->rt_height == b->last_rt_h &&
		    r->rt_pitch == b->last_rt_pitch && r->rt_format == b->last_rt_fmt);
		BOOL same_vp = (b->len > 0 && !need_barrier && b->last_vp_valid &&
		    memcmp(r->viewport, b->last_vp, sizeof(b->last_vp)) == 0);
		BOOL same_prog = (same_rt && r->vs_code == b->last_vs_code && r->fs_code == b->last_fs_code);

		r->batch_flags = LAV5_BATCH_NO_EPILOGUE | (b->len > 0 ? LAV5_BATCH_NO_PROLOGUE : 0u) |
		    (need_barrier ? (LAV5_BATCH_FB_BARRIER | (b->used_depth ? LAV5_BATCH_FLUSH_DEPTH : 0u)) : 0u) |
		    (same_rt ? LAV5_BATCH_SAME_RT : 0u) |
		    (same_vp ? LAV5_BATCH_SAME_VP : 0u) |
		    (same_prog ? LAV5_BATCH_SAME_PROG : 0u);
	}
	n = lav5_build_render(b->words + b->len, gMaxSubmitWords - b->len - DRAW_BATCH_RESERVE_EPILOGUE, r, &why);
	if (n == 0) {
		if (b->len > 0) {
			b->boff = saved_boff;
			if (!drawBatchFlushImpl(b)) {
				return NO;
			}
			goto retry;
		}
		lavlog("draw refused: %s", why != NULL ? why : "?");
		return NO;
	}
	b->len += n;
	b->draws++;
	b->total_draws++;
	b->last_rt_gpu = r->rt_gpu;
	b->last_depth_gpu = r->depth_gpu;
	if (r->depth_gpu != 0) {
		b->used_depth = YES;
	}
	b->last_rt_w = r->rt_width;
	b->last_rt_h = r->rt_height;
	b->last_rt_pitch = r->rt_pitch;
	b->last_rt_fmt = r->rt_format;
	b->last_nrt = r->nrt;
	b->last_vs_code = r->vs_code;
	b->last_fs_code = r->fs_code;
	memcpy(b->last_vp, r->viewport, sizeof(b->last_vp));
	b->last_vp_valid = YES;
	for (uint32_t i = 0; i < r->nrt; i++) {
		if (r->rt[i].valid) {
			drawBatchMarkRT(b, r->rt[i].gpu);
		}
	}
	if (r->depth_gpu != 0) {
		drawBatchMarkRT(b, r->depth_gpu);
	}
	return YES;
}
