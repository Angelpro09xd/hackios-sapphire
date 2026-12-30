/*
 * The render pipeline state: a vertex and a fragment program linked for its attachments.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"
#include "white_fs_bc.h"

BOOL hm_set_vertex_descriptor(arcturus_engine_program *program, MTLVertexDescriptor *descriptor);

/* NEED bytes of the vertex stage's buffer I from its offset, or NULL */
const void *
hm_vs_bytes(arcturus_engine_buffer *const *vs, const uint64_t *offsets, unsigned count, unsigned i, uint64_t need)
{
	if (i >= count || vs[i] == NULL || arcturus_engine_buffer_contents(vs[i]) == NULL || arcturus_engine_buffer_length(vs[i]) < offsets[i] + need) return NULL;
	return (const uint8_t *)arcturus_engine_buffer_contents(vs[i]) + offsets[i];
}

/* the program for a draw whose fragment buffers are BUFFERS: the one compiled for what the deciding buffer holds, or
 * the pipeline's own while that one compiles (on queues of their own: a compilation is 0.4 s on the host and 1 to 2.5 s
 * on the phone, and a frame must not wait for it). HM_SPEC_QUEUES of them, a variant to each in turn: Settings asked
 * for 140 in a minute, one queue took them one after another, and its draws went unspecialised (3 to 8 ms each instead
 * of tens of microseconds) all that time; every thread has its own compiler (arcturus-engine's compiler.cpp), so they
 * compile at once on the cores the window server leaves. HM_SPEC_MAX contents at most a pipeline; past them the pipeline's
 * own.
 *
 * Once a pipeline's specialisations have shown themselves cheap (HM_SPEC_SYNC_AFTER of them, HM_SPEC_SYNC_US each on average
 * at most), a new content's is compiled in the draw that first needs it, not behind it. The glass over Maps (VfxXgh+A3Xghfc)
 * is an uber shader of 57504 instruction words whose specialisations take 64 to 480 and 0 to 5 ms to compile; its contents
 * change as the map moves, and with 64 at most and each new one drawn first by the uber shader, the pass that draws it
 * took 25-27 ms of the GPU in frame after frame once the 64 were spent (tour drw1, 25.11: exactly 64 of them in half a
 * minute of Maps). */
#define HM_SPEC_QUEUES 3
#define HM_SPEC_MAX 1024
#define HM_SPEC_SYNC_AFTER 8
#define HM_SPEC_KINDS 12
#define HM_SPEC_SYNC_US 1200

/* The first vector of the shape's buffer is half its width, half its height, the MODE, and a weight: the shader loads the four at
 * once, so all four were said to choose, and a panel that grew had a program compiled for each size (54 in one gesture).
 * Only the mode chooses. */
static void
hm_narrow_fold(const char *name, uint8_t *fold, unsigned length)
{
	if (length != 288 || strstr(name, "glass_background_sdf") == NULL) return;
	for (unsigned i = 0; i < 48; i++) if (i < 8 || (i >= 12 && i < 16) || i >= 32) fold[i] = 0;   /* (32 on: the corners, which move too) */
	if (hm_fps_on() || hm_tracing()) {
		char line[300]; unsigned n = 0;
		for (unsigned i = 0; i < length && n + 6 < sizeof(line); i += 4) if (fold[i]) n += (unsigned)snprintf(line + n, sizeof(line) - n, " %u", i);
		line[n] = 0;
		hm_print("specialise: %s is chosen by the words at%s\n", name, line);
	}
}

@implementation ArcturusRenderPipelineState

/* the base declares the public protocol itself; declared again so that a conformsToProtocol: is a static yes whatever
 * this Metal's adoption list says, as the sampler does */
+ (void)load
{
	hm_adopt(self, @protocol(MTLRenderPipelineState), "MTLRenderPipelineState");
}

/* boot-arg metal_trace_release (a diagnostic): the release that frees a render pipeline state says so, with its label
 * and who called -- each frame as its image and the offset in it, for the host to name (ipsw dyld a2s). A state freed
 * while a client still draws with it is otherwise seen only as some other object at its address. */
- (oneway void)release
{
	static int traced = -1;

	if (traced < 0) {
		traced = hm_boot_arg_set("metal_trace_release");
	}
	if (traced && [self retainCount] == 1) {
		char what[128];
		NSString *label = [(id<MTLRenderPipelineState>)self label];
		snprintf(what, sizeof(what), "trace: freeing render pipeline state %p \"%s\":", (void *)self,
			 label != nil ? [label UTF8String] : "-");
		hm_print_callers(what);
	}
	[super release];
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithDarwinDevice:(ArcturusDevice *)device program:(arcturus_engine_program *)program
			  descriptor:(MTLRenderPipelineDescriptor *)descriptor
{
	/* the designated initialiser, given a descriptor -newRenderPipelineStateWithDescriptor:error: has already checked
	 * (non-nil, the right class, no tessellation-with-ICB): it keeps the label (copied) and the device, reads
	 * supportIndirectCommandBuffers, textureWriteRoundingMode and meshFunction (nil here), and answers <MTLRenderPipelineState> from them */
	self = [super initWithDevice:device pipelineStateDescriptor:descriptor];
	if (self == nil) {
		arcturus_engine_program_free(program);
		return nil;
	}
	_darwinDevice = [device retain];
	_program = program;
	_darwinUniqueIdentifier = hm_next_resource_id();
	_colorWrites = arcturus_engine_program_color_writes(program);
	_blends = [[[descriptor colorAttachments] objectAtIndexedSubscript:0] isBlendingEnabled];
	for (unsigned i = 0, at = 0; i < 4; i++) {
		MTLRenderPipelineColorAttachmentDescriptor *c = [[descriptor colorAttachments] objectAtIndexedSubscript:i];
		if ([c pixelFormat] == MTLPixelFormatInvalid || at >= sizeof(_attachSays) - 1) continue;
		at += (unsigned)snprintf(_attachSays + at, sizeof(_attachSays) - at, "%u:%u%s w%lx %s s%lu/%lu d%lu/%lu op%lu ", i, (unsigned)[c pixelFormat], _colorWrites >> i & 1 ? "" : "(-)", (unsigned long)[c writeMask],
			[c isBlendingEnabled] ? "blend" : "-", (unsigned long)[c sourceRGBBlendFactor], (unsigned long)[c sourceAlphaBlendFactor], (unsigned long)[c destinationRGBBlendFactor], (unsigned long)[c destinationAlphaBlendFactor], (unsigned long)[c rgbBlendOperation]);
	}
	/* (source over what is there, of attachment 1 alone: over a 0 that is the source itself) */
	MTLRenderPipelineColorAttachmentDescriptor *c1 = [[descriptor colorAttachments] objectAtIndexedSubscript:1];
	if (_colorWrites == 2 && [descriptor rasterSampleCount] <= 1 && [c1 isBlendingEnabled] && [c1 writeMask] == 0xf && ![descriptor isAlphaToCoverageEnabled] &&
	    strncmp(arcturus_engine_program_name(program), "VfxXh+", 6) == 0 &&
	    [c1 rgbBlendOperation] == MTLBlendOperationAdd && [c1 alphaBlendOperation] == MTLBlendOperationAdd &&
	    [c1 sourceRGBBlendFactor] == MTLBlendFactorOne && [c1 sourceAlphaBlendFactor] == MTLBlendFactorOne) {
		_unblended = arcturus_engine_program_new_unblended(program, 1);
	}
	if ([descriptor rasterSampleCount] <= 1 && ![descriptor isAlphaToCoverageEnabled]) {
		MTLRenderPipelineColorAttachmentDescriptor *c0 = [[descriptor colorAttachments] objectAtIndexedSubscript:0];
		const char *name = arcturus_engine_program_name(program);
		const size_t n = strlen(name);
		_cutsHole = _colorWrites == 2 && [c1 isBlendingEnabled] && [c1 writeMask] == 0xf && strncmp(name, "VfxXh+", 6) == 0 &&
			    [c1 rgbBlendOperation] == MTLBlendOperationAdd && [c1 alphaBlendOperation] == MTLBlendOperationAdd &&
			    [c1 sourceRGBBlendFactor] == MTLBlendFactorZero && [c1 sourceAlphaBlendFactor] == MTLBlendFactorZero &&
			    [c1 destinationRGBBlendFactor] == MTLBlendFactorOneMinusSourceAlpha && [c1 destinationAlphaBlendFactor] == MTLBlendFactorOneMinusSourceAlpha;
		_overOne = _colorWrites == 1 && [c0 isBlendingEnabled] && n > 7 && strcmp(name + n - 7, "_IsrcM1") == 0 &&
			   [c0 rgbBlendOperation] == MTLBlendOperationAdd && [c0 alphaBlendOperation] == MTLBlendOperationAdd &&
			   [c0 sourceRGBBlendFactor] == MTLBlendFactorOne && [c0 sourceAlphaBlendFactor] == MTLBlendFactorOne &&
			   [c0 destinationRGBBlendFactor] == MTLBlendFactorOneMinusSourceAlpha && [c0 destinationAlphaBlendFactor] == MTLBlendFactorOneMinusSourceAlpha;
	}
	pthread_mutex_init(&_specLock, NULL);
	hm_path_judge(descriptor, _colorWrites, &_pathRole, &_pathShift, &_pathKeepsOnZero, &_pathZeroes);
	return self;
}

- (unsigned)darwinPathRole { return _pathRole; }
- (unsigned)darwinPathShift { return _pathShift; }
- (BOOL)darwinPathKeepsOnZero { return _pathKeepsOnZero; }
- (BOOL)darwinPathZeroes { return _pathZeroes; }
- (unsigned)darwinColorWrites { return _colorWrites; }
- (BOOL)darwinCutsHole { return _cutsHole; }
- (BOOL)darwinOverOne { return _overOne; }
- (arcturus_engine_program *)darwinUnblended { return _unblended; }
- (BOOL)darwinBlends { return _blends; }
- (const char *)darwinAttachSays { return _attachSays; }
- (arcturus_engine_program *)darwinWhite { return _white; }
- (unsigned)darwinWhiteUv { return _whiteUv; }

/* CoreAnimation's rectangles with four uneven smooth corners (fragment functions ending in _Iues) are white times how much of
 * the pixel the corners leave: 480 instruction words a pixel, 5.6 ms over the whole panel, for a 1 everywhere but at the
 * corners. The program that writes the 1 alone; not made (NULL) when anything is not as expected. */
- (void)darwinMakeWhite:(NSData *)vsAir constants:(const arcturus_engine_constant *)constants count:(unsigned)count descriptor:(MTLRenderPipelineDescriptor *)descriptor
{
	const char *name = arcturus_engine_program_name(_program), *plus = strchr(name, '+');
	const size_t length = strlen(name);
	/* (Tcim: times the colour its vertices give, which is then what the inside has, blended as the rest is) */
	const BOOL colour = strncmp(name, "VfxU10Xh+Tcim", 13) == 0;
	MTLRenderPipelineColorAttachmentDescriptor *c0 = [[descriptor colorAttachments] objectAtIndexedSubscript:0];
	MTLVertexDescriptor *vertex = [descriptor vertexDescriptor];

	if ((strncmp(name, "VfxU10Xh+Timg", 13) != 0 && !colour) || length < 18 || strcmp(name + length - 5, "_Iues") != 0 || strchr(plus, '_') != name + length - 5) return;
	if (_colorWrites != 1 || [descriptor rasterSampleCount] > 1 || vertex == nil || [c0 writeMask] != 0xf || [descriptor isAlphaToCoverageEnabled]) return;
	/* white over what is there, or in its place: both leave white */
	if (!colour && [c0 isBlendingEnabled] && !([c0 rgbBlendOperation] == MTLBlendOperationAdd && [c0 alphaBlendOperation] == MTLBlendOperationAdd &&
	    [c0 sourceRGBBlendFactor] == MTLBlendFactorOne && [c0 sourceAlphaBlendFactor] == MTLBlendFactorOne &&
	    [c0 destinationRGBBlendFactor] == MTLBlendFactorOneMinusSourceAlpha && [c0 destinationAlphaBlendFactor] == MTLBlendFactorOneMinusSourceAlpha)) return;
	MTLVertexAttributeDescriptor *uv = [[vertex attributes] objectAtIndexedSubscript:1];
	if ([uv format] != MTLVertexFormatFloat2 || [uv bufferIndex] != 1 || [uv offset] > 40 || [[[vertex layouts] objectAtIndexedSubscript:1] stride] != 48) return;
	arcturus_engine_program *p = arcturus_engine_program_new_bitcode_samples([vsAir bytes], [vsAir length], constants, count, colour ? color_fs_bc : white_fs_bc,
										  colour ? sizeof(color_fs_bc) : sizeof(white_fs_bc),
										  NULL, 0, NULL, 0, (unsigned)[c0 pixelFormat], 1);
	if (p == NULL || !hm_set_vertex_descriptor(p, vertex)) {
		hm_print("rounded: no white program for %s: %s\n", name, arcturus_engine_error());
		if (p != NULL) arcturus_engine_program_free(p);
		return;
	}
	if (colour) arcturus_engine_program_set_blend(p, [c0 isBlendingEnabled] ? 1 : 0, (unsigned)[c0 rgbBlendOperation], (unsigned)[c0 alphaBlendOperation], (unsigned)[c0 sourceRGBBlendFactor],
						      (unsigned)[c0 destinationRGBBlendFactor], (unsigned)[c0 sourceAlphaBlendFactor], (unsigned)[c0 destinationAlphaBlendFactor], 0xf);
	else arcturus_engine_program_set_blend(p, 0, 0, 0, 1, 0, 1, 0, 0xf);
	_whiteUv = (unsigned)[uv offset];
	_white = p;
}

- (void)dealloc
{
	for (id v in _specOld) arcturus_engine_program_free((arcturus_engine_program *)[v pointerValue]);
	[_specOld release];
	for (id v in [_specialised objectEnumerator]) {
		if ([v isKindOfClass:[NSValue class]]) arcturus_engine_program_free((arcturus_engine_program *)[v pointerValue]);
	}
	[_specialised release];
	[_fsAir release];
	if (_white != NULL) arcturus_engine_program_free(_white);
	if (_unblended != NULL) arcturus_engine_program_free(_unblended);
	if (_program != NULL) {
		arcturus_engine_program_free(_program);   /* a draw in flight keeps its own reference */
	}
	[_darwinDevice release];
	pthread_mutex_destroy(&_specLock);
	[super dealloc];
}

- (arcturus_engine_program *)darwinProgram { return _program; }

/* An uber shader -- a fragment stage of thousands of instructions that reads a small constant buffer -- takes its path
 * through them by that buffer's bytes in every fragment: CoreAnimation's fixed_frag_lph_cpf is 15 000 instructions and
 * one of its draws took 9.6 ms over 1.2 million pixels with its textures' reads gone or not, when the path its
 * configuration takes is 16 to 48 instructions. Such a pipeline keeps its fragment function so that a program can be
 * compiled for each content of the buffer (arcturus_engine_program_specialize). */
- (void)darwinKeepFragment:(NSData *)air constants:(const arcturus_engine_constant *)constants count:(unsigned)count
{
	_specBinding = -1;
	/* (Exclude iconservicesagent explicitly and non-window-server buffers above index 1 so RenderBox's uber_fragment buffer 6
	 * never specialises into partial icons, while SpringBoard/Preferences/Control Center uber shaders do.) */
	if (hm_spec_off() || arcturus_engine_program_stage_words(_program, 1) < hm_spec_words() || hm_spec_process_excluded()) return;
	/* (the glass of a shape given by its distance -- the keyboard's, the notifications' -- takes its path by a buffer of 288 bytes; at
	 * 256 another one was taken, which decides nothing, and it drew at 3936 words: 8.8 ms a frame for the keyboard's) */
	const unsigned limit = strstr(arcturus_engine_program_name(_program), "glass_background_sdf") != NULL ? 512 : 256;
	for (unsigned i = 0; i < arcturus_engine_program_resource_count(_program, 1); i++) {
		unsigned kind, index, size;

		if (arcturus_engine_program_resource(_program, 1, i, &kind, &index, &size) == 0 && kind == ARCTURUS_ENGINE_RESOURCE_CONSTANT_BUFFER &&
		    size != 0 && size <= limit && (_specBinding < 0 || (unsigned)index < (unsigned)_specBinding)) {
			_specBinding = (int)index;
			_specLength = size;
		}
	}
	if (_specBinding < 0 || (!hm_window_server() && _specBinding > 1)) {
		_specBinding = -1;
		return;
	}
	_fsAir = [air retain];
	_fsConstantCount = count < 64 ? count : 64;
	memcpy(_fsConstants, constants, _fsConstantCount * sizeof(*constants));
	_specialised = [[NSMutableDictionary alloc] init];
}

/* the program for the BYTES that choose, whose hash is HASH, where the next draws look first; with _specLock held */
- (void)darwinRemember:(arcturus_engine_program *)program bytes:(const void *)bytes hash:(uint64_t)hash
{
	if (_specLength > sizeof(_specFast[0].bytes)) return;
	const unsigned slot = _specFastNext++ % (sizeof(_specFast) / sizeof(_specFast[0]));
	_specFast[slot].hash = hash;
	_specFast[slot].prog = program;
	_specFast[slot].len = (uint16_t)_specLength;
	memcpy(_specFast[slot].bytes, bytes, _specLength);
}

/*
 * A content not seen before, in CHOSEN: whether one of its words shows itself to be no choice. The glass of Safari's bars has
 * springs among the words that choose (0.9985, 1.0004, 1.0015 ...): every scroll of a page compiled 4 to 6 programs more, in the
 * frame's own time, 24 000 of them on the disk. Such a word leaves the fold: the program reads it, and one program serves all its
 * values. With _specLock held.
 */
- (BOOL)darwinNarrowBy:(const uint8_t *)chosen
{
	BOOL narrowed = NO;

	for (unsigned w = 0; w < _specLength / 4 && w < 128; w++) {
		uint32_t v, fold;
		unsigned k = 0;

		memcpy(&fold, _specFold + 4 * w, 4);
		if (fold == 0) continue;
		memcpy(&v, chosen + 4 * w, 4);
		/* (an amount: a set of flags or a count read as a float is next to nothing, and a word of those always chooses) */
		float amount;
		memcpy(&amount, &v, 4);
		amount = fabsf(amount);
		/* (or one of its halves an amount of 16 bits, 6e-5 to 1024, and the other one too or nothing) */
		const unsigned low = v & 0x7fff, high = v >> 16 & 0x7fff;
		const BOOL halves = (low != 0 || high != 0) && (low == 0 || (low >= 0x400 && low < 0x6400)) && (high == 0 || (high >= 0x400 && high < 0x6400));
		if (!(amount > 1e-5f && amount < 1e6f) && !halves) continue;
		while (k < _specKinds[w] && _specSeen[w][k] != v) k++;
		if (k < _specKinds[w]) continue;
		if (k < HM_SPEC_KINDS) {
			_specSeen[w][_specKinds[w]++] = v;
			continue;
		}
		memset(_specFold + 4 * w, 0, 4);
		narrowed = YES;
		hm_print("specialise: %s: the word at %u is an animation's, not a choice: read by the program from now on\n",
			 arcturus_engine_program_name(_program), 4 * w);
	}
	if (!narrowed) return NO;
	/* (a key of before says 0 where a word has left: none of them may be found under the new choosing bytes) */
	if (_specOld == nil) _specOld = [[NSMutableArray alloc] init];
	for (id v in [_specialised objectEnumerator]) if ([v isKindOfClass:[NSValue class]]) [_specOld addObject:v];
	[_specialised removeAllObjects];
	memset(_specFast, 0, sizeof(_specFast));
	__atomic_add_fetch(&_specGen, 1, __ATOMIC_RELEASE);
	NSData *fold = [NSData dataWithBytes:_specFold length:_specLength];
	[self retain];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		hm_fold_keep(hm_fold_key(_fsAir, _fsConstants, _fsConstantCount, _specBinding, _specLength), [fold bytes], _specLength);
		[self release];
	});
	return YES;
}

/* the program P made for KEY when the choosing bytes were those of GEN: filed, unless they have become others; with _specLock held */
- (BOOL)darwinFile:(arcturus_engine_program *)p key:(NSData *)key gen:(unsigned)gen
{
	if (gen != _specGen) {
		if (p != NULL) {
			if (_specOld == nil) _specOld = [[NSMutableArray alloc] init];
			[_specOld addObject:[NSValue valueWithPointer:p]];
		}
		return NO;
	}
	[_specialised setObject:p != NULL ? (id)[NSValue valueWithPointer:p] : (id)@"refused" forKey:key];
	return YES;
}

- (arcturus_engine_program *)darwinProgramFor:(arcturus_engine_buffer *const *)buffers offsets:(const uint64_t *)offsets count:(unsigned)count
{
	static dispatch_queue_t compiling[HM_SPEC_QUEUES];
	static unsigned turn;
	static dispatch_once_t once;

	if (_specBinding < 0) return _program;
	if (_specLength == 288 && hm_live_int("sdfspec", 1) == 0) return _program;   /* (arcturus.live, to measure what it gives) */
	if ((unsigned)_specBinding >= count || buffers[_specBinding] == NULL) return [self darwinSpecSaid:1], _program;
	const uint8_t *bytes = (const uint8_t *)arcturus_engine_buffer_contents(buffers[_specBinding]);
	const uint64_t length = arcturus_engine_buffer_length(buffers[_specBinding]), at = offsets[_specBinding];
	if (bytes == NULL || at > length || length - at < _specLength) return [self darwinSpecSaid:1], _program;
	dispatch_once(&once, ^{
		/* Run background shader specialization at USER_INITIATED so missing glass variants finish rapidly on A78 cores
		 * instead of starving on utility queues while frames fall back to unspecialized uber shaders. */
		dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
		for (unsigned i = 0; i < HM_SPEC_QUEUES; i++) {
			compiling[i] = dispatch_queue_create("org.arcturus.engine.specialise", attr);
		}
	});
	/* the bytes that choose the path, found once (a translation of the uber shader: on a queue of the compiles, the frame
	 * drawn meanwhile by its own program); with boot-arg metal_spec_whole=1, every byte, as before */
	BOOL ask = NO;
	pthread_mutex_lock(&_specLock);
	if (!_specFoldKnown && !_specFoldAsked) _specFoldAsked = ask = YES;
	pthread_mutex_unlock(&_specLock);
	/* (said before, by this process or on an earlier boot: hm_fold_known) */
	const uint64_t foldKey = ask ? hm_fold_key(_fsAir, _fsConstants, _fsConstantCount, _specBinding, _specLength) : 0;
	if (ask && !hm_boot_arg_set("metal_spec_whole=1")) {
		uint8_t fold[512];
		if (hm_fold_known(foldKey, fold, _specLength)) {
			pthread_mutex_lock(&_specLock);
			memcpy(_specFold, fold, _specLength);
			hm_narrow_fold(arcturus_engine_program_name(_program), _specFold, _specLength);
			__atomic_store_n(&_specFoldKnown, YES, __ATOMIC_RELEASE);   /* (read without the lock below) */
			pthread_mutex_unlock(&_specLock);
			ask = NO;
		}
	}
	if (ask) {
		[self retain];
		dispatch_async(compiling[__atomic_fetch_add(&turn, 1, __ATOMIC_RELAXED) % HM_SPEC_QUEUES], ^{
			uint8_t fold[512];
			static int whole = -1;
			if (whole < 0) whole = hm_boot_arg_set("metal_spec_whole=1");
			int ok = !whole ? arcturus_engine_function_control_bytes([_fsAir bytes], [_fsAir length], _fsConstants, _fsConstantCount,
									      (unsigned)_specBinding, _specLength, fold) : -1;
			unsigned control = 0;
			for (unsigned i = 0; i < _specLength; i++) {
				if (ok != 0) fold[i] = 1;   /* (not said: every byte, as before) */
				control += fold[i] != 0;
			}
			if (hm_fps_on()) {
				hm_print("specialise: %s: %u of the %u bytes of its buffer %d choose its path%s\n", arcturus_engine_program_name(_program),
					 control, _specLength, _specBinding, ok != 0 ? (whole ? " (metal_spec_whole=1)" : " (not said: all of them)") : "");
			}
			pthread_mutex_lock(&_specLock);
			memcpy(_specFold, fold, _specLength);
			hm_narrow_fold(arcturus_engine_program_name(_program), _specFold, _specLength);
			__atomic_store_n(&_specFoldKnown, YES, __ATOMIC_RELEASE);
			pthread_mutex_unlock(&_specLock);
			if (ok == 0 && !whole) hm_fold_keep(foldKey, fold, _specLength);
			[self release];
		});
	}
	if (!__atomic_load_n(&_specFoldKnown, __ATOMIC_ACQUIRE)) return [self darwinSpecSaid:2], _program;
	uint8_t chosen[512];
	const unsigned gen = __atomic_load_n(&_specGen, __ATOMIC_ACQUIRE);
	NSData *foldNow = nil;
	uint64_t fastHash = 0xcbf29ce484222325ull;
	for (unsigned i = 0; i < _specLength; i++) {
		const uint8_t v = _specFold[i] != 0 ? bytes[at + i] : 0;
		chosen[i] = v;
		fastHash = (fastHash ^ v) * 0x100000001b3ull;
	}
	arcturus_engine_program *found = _program;
	BOOL start = NO, cheap = NO;
	unsigned why = 3;

	pthread_mutex_lock(&_specLock);
	if (gen != _specGen) {                          /* (narrowed by another thread as the bytes were read) */
		pthread_mutex_unlock(&_specLock);
		return [self darwinSpecSaid:3], _program;
	}
	if (_specLength <= sizeof(_specFast[0].bytes)) {
		for (unsigned i = 0; i < 32; i++) {
			if (_specFast[i].prog != NULL && _specFast[i].hash == fastHash && _specFast[i].len == _specLength &&
			    memcmp(_specFast[i].bytes, chosen, _specLength) == 0) {
				found = _specFast[i].prog;
				break;
			}
		}
	}
	if (found != _program) {
		/* Fast cache hit: no NSData allocation, no NSDictionary hash. */
	} else {
		NSData *key = [[NSData alloc] initWithBytes:chosen length:_specLength];
		id have = [_specialised objectForKey:key];

		if ([have isKindOfClass:[NSValue class]]) {
			found = (arcturus_engine_program *)[have pointerValue];
			if (found != _program) [self darwinRemember:found bytes:chosen hash:fastHash];
		} else if (have == nil && [self darwinNarrowBy:chosen]) {
			[key release];
			pthread_mutex_unlock(&_specLock);
			return [self darwinProgramFor:buffers offsets:offsets count:count];
		} else if (have == nil && [_specialised count] < HM_SPEC_MAX) {
			foldNow = [NSData dataWithBytes:_specFold length:_specLength];
			[_specialised setObject:[NSNull null] forKey:key];
			start = YES;
			unsigned fast = 0;
			for (unsigned i = 0; i < 8; i++) fast += _specRecentNs[i] != 0 && _specRecentNs[i] <= (uint32_t)HM_SPEC_SYNC_US * 1000;
			/* (most of the last 8: the first of a module is its translation, 0.15-1 s, and a few miss the stage cache) */
			cheap = _specCompiled >= HM_SPEC_SYNC_AFTER && fast >= 6;
		} else if (have == nil) {
			why = 4;
		} else if (have != [NSNull null]) {
			why = 5;
		}
		[key release];
	}
	pthread_mutex_unlock(&_specLock);
	if (found != _program) {
		[self darwinSpecSaid:0];
		return found;
	}
	NSData *key = start ? [NSData dataWithBytes:chosen length:_specLength] : nil;
	if (start && cheap) {
		/* (here and now: cheaper than a frame of the uber shader) */
		struct timespec t0, t1;

		clock_gettime(CLOCK_MONOTONIC, &t0);
		arcturus_engine_program *p = arcturus_engine_program_specialize_part(_program, [_fsAir bytes], [_fsAir length], _fsConstants,
									      _fsConstantCount, (unsigned)_specBinding, [key bytes], [foldNow bytes],
									      [key length]);
		clock_gettime(CLOCK_MONOTONIC, &t1);
		pthread_mutex_lock(&_specLock);
		if (p != NULL) {
			const uint64_t ns = (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000000ull + (uint64_t)(t1.tv_nsec - t0.tv_nsec);
			if ([self darwinFile:p key:key gen:gen]) [self darwinRemember:p bytes:chosen hash:fastHash];
			_specRecentNs[_specCompiled % 8] = (uint32_t)MIN(ns, (uint64_t)UINT32_MAX);
			_specCompiled++;
			_specCompileNs += ns;
		} else {
			[self darwinFile:NULL key:key gen:gen];   /* (drawn by the pipeline's own program from now on) */
		}
		pthread_mutex_unlock(&_specLock);
		if (p == NULL) {
			hm_print("specialise: %s for its buffer %d: %s; its own program goes on for that content\n", arcturus_engine_program_name(_program),
				 _specBinding, arcturus_engine_error());
		} else {
			[self darwinSpecSaid:0];
			return p;
		}
		start = NO;
		why = 5;
	}
	if (start) {
		/* (one the stage cache holds, from this boot or an earlier one, taken here and now: no compile, a file read, the
		 * frame not drawn by the uber shader meanwhile) */
		arcturus_engine_program *p = arcturus_engine_program_specialize_cached(_program, [_fsAir bytes], [_fsAir length], _fsConstants,
										 _fsConstantCount, (unsigned)_specBinding, [key bytes], [foldNow bytes],
										 [key length]);
		if (p != NULL) {
			pthread_mutex_lock(&_specLock);
			if ([self darwinFile:p key:key gen:gen]) [self darwinRemember:p bytes:chosen hash:fastHash];
			pthread_mutex_unlock(&_specLock);
			[self darwinSpecSaid:0];
			return p;
		}
	}
	if (start) {
		[self retain];
		dispatch_async(compiling[__atomic_fetch_add(&turn, 1, __ATOMIC_RELAXED) % HM_SPEC_QUEUES], ^{
			struct timespec t0, t1;

			clock_gettime(CLOCK_MONOTONIC, &t0);
			arcturus_engine_program *p = arcturus_engine_program_specialize_part(_program, [_fsAir bytes], [_fsAir length], _fsConstants,
										      _fsConstantCount, (unsigned)_specBinding, [key bytes], [foldNow bytes],
										      [key length]);
			clock_gettime(CLOCK_MONOTONIC, &t1);
			if (p == NULL) {
				hm_print("specialise: %s for its buffer %d: %s; its own program goes on\n", arcturus_engine_program_name(_program), _specBinding,
					 arcturus_engine_error());
			} else if (hm_fps_on()) {
				/* (and what it was compiled from, for metal/tools/sweep on the host: -f fnv:HEX, -k BINDING=the
				 * bytes in hex, -c each constant as INDEX=0xBITS) */
				char what[512];
				size_t n = 0;
				const uint8_t *k = [key bytes];
				for (NSUInteger i = 0; i < [key length] && n + 3 < sizeof(what); i++) n += (size_t)snprintf(what + n, sizeof(what) - n, "%02x", k[i]);
				for (unsigned i = 0; i < _fsConstantCount && n + 24 < sizeof(what); i++) {
					n += (size_t)snprintf(what + n, sizeof(what) - n, " %u=%llx", _fsConstants[i].index, (unsigned long long)_fsConstants[i].bits);
				}
				uint64_t fnv = 0xcbf29ce484222325ull;
				const uint8_t *a = [_fsAir bytes];
				for (NSUInteger i = 0; i < [_fsAir length]; i++) fnv = (fnv ^ a[i]) * 0x100000001b3ull;
				/* (boot-arg metal_air_dump=1: the module itself, once for each, in lines of 400 bytes as hex --
				 * "airdump: FNV LENGTH OFFSET HEX" -- for the host to put together again: CoreAnimation builds its uber
				 * shader at run time, and no metallib on the disk holds it. 400 bytes a line: the console cuts a line at
				 * 1022 characters, and 480 lost the last three of each) */
				static uint64_t dumped[8];
				static int dump = -1;
				if (dump < 0) {
					dump = hm_boot_arg_set("metal_air_dump=1");
				}
				for (unsigned d = 0; dump && d < 8; d++) {
					if (dumped[d] == fnv) break;
					if (dumped[d] != 0) continue;
					dumped[d] = fnv;
					for (NSUInteger off = 0; off < [_fsAir length]; off += 400) {
						char hex[801];
						const NSUInteger end = MIN([_fsAir length], off + 400);
						for (NSUInteger i = off; i < end; i++) snprintf(hex + 2 * (i - off), 3, "%02x", a[i]);
						hm_print("airdump: %016llx %lu %lu %s\n", (unsigned long long)fnv, (unsigned long)[_fsAir length], (unsigned long)off, hex);
					}
					break;
				}
				hm_print("specialise: %s for %u bytes of its buffer %d: %u instruction words, not %u, in %.0f ms; from AIR of %lu bytes "
					 "fnv %016llx, %s\n", arcturus_engine_program_name(_program), _specLength, _specBinding, arcturus_engine_program_stage_words(p, 1),
					 arcturus_engine_program_stage_words(_program, 1), (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6,
					 (unsigned long)[_fsAir length], (unsigned long long)fnv, what);
			}
			pthread_mutex_lock(&_specLock);
			if (p != NULL) {
				const uint64_t ns = (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000000ull + (uint64_t)(t1.tv_nsec - t0.tv_nsec);
				if ([self darwinFile:p key:key gen:gen]) [self darwinRemember:p bytes:[key bytes] hash:fastHash];
				_specRecentNs[_specCompiled % 8] = (uint32_t)MIN(ns, (uint64_t)UINT32_MAX);
				_specCompiled++;
				_specCompileNs += ns;
			} else {
				[self darwinFile:NULL key:key gen:gen];
			}
			pthread_mutex_unlock(&_specLock);
			[self release];
		});
	}
	[self darwinSpecSaid:why];
	return _program;
}

/* (metal_fps) a draw counted by how its program was chosen (see _specDraws), and every 600 of them a line */
- (void)darwinSpecSaid:(unsigned)why
{
	if (!hm_fps_on()) return;
	unsigned all = 0;
	pthread_mutex_lock(&_specLock);
	_specDraws[why]++;
	for (unsigned i = 0; i < 6; i++) all += _specDraws[i];
	if (all < 600) {
		pthread_mutex_unlock(&_specLock);
		return;
	}
	hm_print("specialise: %s: of %u draws %u specialised; by its own program %u (buffer missing or short), %u (the choosing bytes not "
		 "known yet), %u (their program compiling), %u (%u contents, no more), %u (their program refused); %u compiled, "
		 "%llu us each on average\n",
		 arcturus_engine_program_name(_program), all, _specDraws[0], _specDraws[1], _specDraws[2], _specDraws[3], _specDraws[4],
		 HM_SPEC_MAX, _specDraws[5], _specCompiled, _specCompiled ? (unsigned long long)(_specCompileNs / _specCompiled / 1000) : 0ull);
	memset(_specDraws, 0, sizeof(_specDraws));
	pthread_mutex_unlock(&_specLock);
}

/* The base's uniqueIdentifier is a nil-stub and its gpuResourceID is the resourceIndex ivar (0): a pipeline would be
 * told apart from every other by nothing. Answered from the textures' counter, for the same reason (never 0, never an
 * address). Matters only to argument buffers and indirect command buffers, neither of which is here. */
- (uint64_t)uniqueIdentifier { return _darwinUniqueIdentifier; }

- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { _darwinUniqueIdentifier };

	return rid;
}

@end
