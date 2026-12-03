//-----------------------------------------------------------------------------
// webOS: presentation through LG's wl_mali buffers, for an optional, user-supplied libmali r46p0 on the r56p0 kernel
// driver (env WEBOS_WLMALI=1, set by the script that starts the game with it; the system libmali uses SDL's EGL
// window surface). If Setup fails, sdlmgr.cpp restarts the game on the system libmali.
//
// r46p0's EGL cannot make a Wayland window surface (its Wayland platform needs wl_drm, the compositor only offers
// LG's wl_mali). So the game gets a surfaceless EGL context and its own small swapchain: NBUF buffers allocated by
// the compositor through wl_mali.alloc_buffer and imported as AFBC dma-bufs into sRGB renderbuffers. GL framebuffer
// 0 is virtual: togl's GL thread binds the current buffer's FBO whenever the engine binds 0 (g_nWebOSWinFBO,
// glthread.cpp), so the usual present blit lands in that buffer unchanged (sRGB to sRGB). At Present the GL thread
// puts a fence behind the frame and hands the buffer to a present thread, which waits for the fence and the
// compositor's frame callback and then commits; the GL thread goes on with the next free buffer and only waits
// when all of them are in use. With a least time between presents (g_flWebOSPresentPacing, set by
// engine/webos_panelrate.cpp) the present thread also holds each commit back to its flip: see PresentThread.
// SDL cannot export a window of this non-GL SDL window, so the exported video window for media played through the
// media server (engine/webos_panelrate.cpp) is made here too, with wl_webos_foreign.
//-----------------------------------------------------------------------------
#include <math.h>
#include <pthread.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>

namespace WebOSWLM
{
struct wl_proxy;
struct wl_display;
struct wl_event_queue;
struct wl_message { const char *name; const char *signature; const void **types; };
struct wl_interface { const char *name; int version; int method_count; const wl_message *methods; int event_count; const wl_message *events; };

static struct
{
	wl_event_queue *( *create_queue )( wl_display * );
	void *( *create_wrapper )( void * );
	void ( *set_queue )( wl_proxy *, wl_event_queue * );
	wl_proxy *( *marshal_constructor )( wl_proxy *, uint32_t, const wl_interface *, ... );
	wl_proxy *( *marshal_constructor_versioned )( wl_proxy *, uint32_t, const wl_interface *, uint32_t, ... );
	void ( *marshal )( wl_proxy *, uint32_t, ... );
	int ( *add_listener )( wl_proxy *, void ( ** )( void ), void * );
	void ( *destroy )( wl_proxy * );
	int ( *roundtrip_queue )( wl_display *, wl_event_queue * );
	int ( *dispatch_queue_pending )( wl_display *, wl_event_queue * );
	int ( *prepare_read_queue )( wl_display *, wl_event_queue * );
	int ( *read_events )( wl_display * );
	void ( *cancel_read )( wl_display * );
	int ( *get_fd )( wl_display * );
	int ( *flush )( wl_display * );
	const wl_interface *pBuffer, *pCallback, *pRegistry, *pCompositor, *pRegion, *pSurface;
} wl;

typedef void *( *t_eglGetProcAddress )( const char * );
static struct
{
	void *( *GetDisplay )( void * );
	unsigned ( *Initialize )( void *, int *, int * );
	unsigned ( *ChooseConfig )( void *, const int *, void **, int, int * );
	unsigned ( *BindAPI )( unsigned );
	void *( *CreateContext )( void *, void *, void *, const int * );
	unsigned ( *MakeCurrent )( void *, void *, void *, void * );
	int ( *GetError )( void );
	void *( *CreateImage )( void *, void *, unsigned, void *, const int * );
	void *( *CreateSync )( void *, unsigned, const int * );
	int ( *ClientWaitSync )( void *, void *, int, unsigned long long );
	unsigned ( *DestroySync )( void *, void * );
	void ( *GenRenderbuffers )( int, unsigned * );
	void ( *BindRenderbuffer )( unsigned, unsigned );
	void ( *ImageTargetRenderbufferStorage )( unsigned, void * );
	void ( *GenFramebuffers )( int, unsigned * );
	void ( *BindFramebuffer )( unsigned, unsigned );
	void ( *FramebufferRenderbuffer )( unsigned, unsigned, unsigned, unsigned );
	unsigned ( *CheckFramebufferStatus )( unsigned );
	void ( *ClearColor )( float, float, float, float );
	void ( *Clear )( unsigned );
	void ( *Flush )( void );
	void ( *Viewport )( int, int, int, int );
} egl;

enum { NBUF = 4 };
enum { BUF_FREE, BUF_RENDER, BUF_QUEUED, BUF_SHOWN };
struct Buf_t { wl_proxy *pBuffer; int fd, stride; unsigned size; void *pImage; unsigned rb, fbo; volatile int state; };

static bool s_bOn = false;
static void *s_pDpy = NULL, *s_pCtx = NULL;
static wl_display *s_pWLDisplay = NULL;
static wl_event_queue *s_pQueue = NULL;
static wl_proxy *s_pSurface = NULL, *s_pMali = NULL, *s_pCompositor = NULL, *s_pForeign = NULL;
static Buf_t s_Bufs[NBUF];
static int s_nW = 0, s_nH = 0, s_nCurrent = -1;
static pthread_mutex_t s_Mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_Cond = PTHREAD_COND_INITIALIZER;
// FIFO of frames handed to the present thread (buffer index + GPU fence), oldest first
static int s_Queue[NBUF];
static void *s_QueueSync[NBUF];
static int s_nQueueHead = 0, s_nQueueCount = 0;
static int s_nWakeFd = -1;
static volatile int s_nFramePending = 0;
static double s_flFrameDone = 0.0, s_flCommit = 0.0;	// present thread: last frame callback, last commit

// ---- Wayland listeners (dispatched on our own queue by the present thread, or during setup) ----
static void OnRegistryGlobal( void *, wl_proxy *pRegistry, uint32_t name, const char *pIface, uint32_t ver );
static void OnRegistryRemove( void *, wl_proxy *, uint32_t ) {}
static void ( *s_RegistryListener[2] )( void ) = { (void (*)( void ))&OnRegistryGlobal, (void (*)( void ))&OnRegistryRemove };

static const wl_interface *s_AllocTypes[6];
static const wl_interface *s_ImportTypes[9];
static const wl_interface *s_NoTypes[2];
static const wl_interface *s_AllocedTypes[5];
static const wl_interface *s_ScanoutTypes[2];
static wl_message s_MaliRequests[2] = { { "alloc_buffer", "nuuuuu", (const void **)s_AllocTypes }, { "import_buffer", "niiuuuuui", (const void **)s_ImportTypes } };
static wl_message s_MaliEvents[3] = { { "format", "uu", (const void **)s_NoTypes }, { "buffer_allocated", "ohiiu", (const void **)s_AllocedTypes }, { "enable_scanout", "ou", (const void **)s_ScanoutTypes } };
static wl_interface s_MaliIface = { "wl_mali", 1, 2, s_MaliRequests, 3, s_MaliEvents };
// wl_webos_foreign / wl_webos_exported, version 1: only the requests and events used here (methods in protocol order)
static const wl_interface *s_ExportTypes[3];		// export_element: new wl_webos_exported, wl_surface, type
static const wl_interface *s_SetExportedTypes[2];	// set_exported_window: source, destination wl_region
static wl_message s_ForeignRequests[2] = { { "destroy", "", (const void **)s_NoTypes }, { "export_element", "nou", (const void **)s_ExportTypes } };
static wl_message s_ExportedRequests[2] = { { "destroy", "", (const void **)s_NoTypes }, { "set_exported_window", "oo", (const void **)s_SetExportedTypes } };
static wl_message s_ExportedEvents[1] = { { "window_id_assigned", "su", (const void **)s_NoTypes } };
static wl_interface s_ForeignIface = { "wl_webos_foreign", 1, 2, s_ForeignRequests, 0, NULL };
static wl_interface s_ExportedIface = { "wl_webos_exported", 1, 2, s_ExportedRequests, 1, s_ExportedEvents };

static void OnRegistryGlobal( void *, wl_proxy *pRegistry, uint32_t name, const char *pIface, uint32_t )
{
	if ( !strcmp( pIface, "wl_mali" ) && !s_pMali )
		s_pMali = wl.marshal_constructor_versioned( pRegistry, 0 /* bind */, &s_MaliIface, 1, name, s_MaliIface.name, 1, NULL );
	else if ( !strcmp( pIface, "wl_compositor" ) && !s_pCompositor )
		s_pCompositor = wl.marshal_constructor_versioned( pRegistry, 0, wl.pCompositor, 1, name, wl.pCompositor->name, 1, NULL );
	else if ( !strcmp( pIface, "wl_webos_foreign" ) && !s_pForeign )
		s_pForeign = wl.marshal_constructor_versioned( pRegistry, 0, &s_ForeignIface, 1, name, s_ForeignIface.name, 1, NULL );
}
static void OnMaliFormat( void *, wl_proxy *, uint32_t, uint32_t ) {}
static void OnMaliAllocated( void *, wl_proxy *, wl_proxy *pBuffer, int32_t fd, int32_t, int32_t stride, uint32_t size )
{
	for ( int i = 0; i < NBUF; i++ )
		if ( s_Bufs[i].pBuffer == pBuffer )
		{
			s_Bufs[i].fd = fd;
			s_Bufs[i].stride = stride;
			s_Bufs[i].size = size;
		}
}
static void OnMaliScanout( void *, wl_proxy *, wl_proxy *, uint32_t ) {}
static void ( *s_MaliListener[3] )( void ) = { (void (*)( void ))&OnMaliFormat, (void (*)( void ))&OnMaliAllocated, (void (*)( void ))&OnMaliScanout };

static void OnBufferRelease( void *pData, wl_proxy * )
{
	Buf_t *b = (Buf_t *)pData;
	pthread_mutex_lock( &s_Mutex );
	if ( b->state == BUF_SHOWN )
		b->state = BUF_FREE;
	pthread_cond_broadcast( &s_Cond );
	pthread_mutex_unlock( &s_Mutex );
}
static void ( *s_BufferListener[1] )( void ) = { (void (*)( void ))&OnBufferRelease };

static double s_flIdeal = 0.0;	// paced presents: ideal display time of the last frame

static void OnFrameDone( void *, wl_proxy *pCallback, uint32_t )
{
	s_nFramePending = 0;
	s_flFrameDone = Plat_FloatTime();
	wl.destroy( pCallback );
}
static void ( *s_FrameListener[1] )( void ) = { (void (*)( void ))&OnFrameDone };

// read and dispatch our queue's events, waiting up to nTimeoutMs (or for the wake fd)
static void PumpEvents( int nTimeoutMs )
{
	if ( wl.prepare_read_queue( s_pWLDisplay, s_pQueue ) != 0 )
	{
		wl.dispatch_queue_pending( s_pWLDisplay, s_pQueue );
		return;
	}
	wl.flush( s_pWLDisplay );
	struct pollfd pfd[2] = { { wl.get_fd( s_pWLDisplay ), POLLIN, 0 }, { s_nWakeFd, POLLIN, 0 } };
	if ( poll( pfd, 2, nTimeoutMs ) > 0 && ( pfd[0].revents & POLLIN ) )
		wl.read_events( s_pWLDisplay );
	else
		wl.cancel_read( s_pWLDisplay );
	if ( pfd[1].revents & POLLIN )
	{
		uint64_t v;
		if ( read( s_nWakeFd, &v, sizeof( v ) ) < 0 ) {}
	}
	wl.dispatch_queue_pending( s_pWLDisplay, s_pQueue );
}

// present thread: until flAt, still dispatching events
static void WaitUntil( double flAt )
{
	for ( ;; )
	{
		const double flLeft = flAt - Plat_FloatTime();
		if ( flLeft <= 0.0 )
			return;
		if ( flLeft > 0.002 )
			PumpEvents( (int)( flLeft * 1000.0 ) - 1 );
		else
			usleep( (useconds_t)( flLeft * 1e6 ) + 1 );
	}
}

// present thread: fence -> one commit per compositor frame callback
static void *PresentThread( void * )
{
	prctl( PR_SET_NAME, "WLMPresent" );
	for ( ;; )
	{
		pthread_mutex_lock( &s_Mutex );
		const int n = s_nQueueCount ? s_Queue[s_nQueueHead] : -1;
		void *pSync = s_nQueueCount ? s_QueueSync[s_nQueueHead] : NULL;
		pthread_mutex_unlock( &s_Mutex );
		if ( n < 0 )
		{
			PumpEvents( 100 );
			continue;
		}
		const double flFence = Plat_FloatTime();
		if ( pSync )
		{
			egl.ClientWaitSync( s_pDpy, pSync, 0, ~0ull );	// EGL_FOREVER_KHR
			egl.DestroySync( s_pDpy, pSync );
		}
		// one commit per refresh: wait for the previous commit's frame callback
		const double flStart = Plat_FloatTime();
		while ( s_nFramePending && Plat_FloatTime() - flStart < 0.1 )
			PumpEvents( 20 );
		const float flInterval = g_flWebOSPresentPacing[1];
		if ( flInterval > 0.0f && s_flCommit > 0.0 )
		{
			// Display times follow an ideal timeline advanced by exactly the cap interval (90 on a 120 Hz grid
			// alternates 1 and 2 slots). The frame goes to the flip nearest its ideal time, at least one slot after
			// the last shown frame. It is committed right after the flip before that one (at once for a one-slot frame),
			// which gives the compositor a whole slot and cannot show it early.
			const double flSlot = g_flWebOSPresentPacing[0] > 0.0f ? g_flWebOSPresentPacing[0] : 1.0 / 60.0;
			const double flShown = s_flFrameDone > s_flCommit ? s_flFrameDone : s_flCommit + flSlot;	// last frame's flip
			double flIdeal = s_flIdeal + flInterval;
			if ( flIdeal < flShown + 0.5 * flSlot || flIdeal > flShown + flInterval + flSlot )
				flIdeal = flShown + flInterval;	// fell behind, or the timeline is stale: restart it
			double k = floor( ( flIdeal - flShown ) / flSlot + 0.5 );
			if ( k < 1.0 )
				k = 1.0;
			const double flFlip = flShown + k * flSlot;
			s_flIdeal = flIdeal;
			WaitUntil( flFlip - flSlot );	// flShown is a callback time, already just after its flip
		}
		g_flWebOSWLMWait[1] = (float)( ( flStart - flFence ) * 1000.0 );
		g_flWebOSWLMWait[2] = (float)( ( Plat_FloatTime() - flStart ) * 1000.0 );
		s_nFramePending = 1;
		s_flCommit = Plat_FloatTime();
		wl_proxy *pCallback = wl.marshal_constructor( s_pSurface, 3 /* wl_surface.frame */, wl.pCallback, NULL );
		if ( pCallback )
			wl.add_listener( pCallback, s_FrameListener, NULL );
		else
			s_nFramePending = 0;
		pthread_mutex_lock( &s_Mutex );
		s_Bufs[n].state = BUF_SHOWN;
		s_nQueueHead = ( s_nQueueHead + 1 ) % NBUF;
		s_nQueueCount--;
		pthread_cond_broadcast( &s_Cond );
		pthread_mutex_unlock( &s_Mutex );
		wl.marshal( s_pSurface, 1 /* attach */, s_Bufs[n].pBuffer, 0, 0 );
		wl.marshal( s_pSurface, 2 /* damage */, 0, 0, s_nW, s_nH );
		wl.marshal( s_pSurface, 6 /* commit */ );
		wl.flush( s_pWLDisplay );
	}
	return NULL;
}

static bool Fail( const char *pWhat )
{
	printf( "WEBOS wl_mali: %s failed (egl error 0x%x)\n", pWhat, egl.GetError ? egl.GetError() : 0 );
	return false;
}

// main thread, after SDL made the (non-GL) window: EGL context + swapchain. Leaves the context current here.
static bool Setup( SDL_Window *pWindow, int nW, int nH, void *hEGL )
{
	void *hWL = dlopen( "libwayland-client.so.0", RTLD_NOW );
	if ( !hWL || !hEGL )
		return Fail( "dlopen" );
#define WLSYM( member, name ) *(void **)&wl.member = dlsym( hWL, name ); if ( !wl.member ) return Fail( name );
	WLSYM( create_queue, "wl_display_create_queue" )
	WLSYM( create_wrapper, "wl_proxy_create_wrapper" )
	WLSYM( set_queue, "wl_proxy_set_queue" )
	WLSYM( marshal_constructor, "wl_proxy_marshal_constructor" )
	WLSYM( marshal_constructor_versioned, "wl_proxy_marshal_constructor_versioned" )
	WLSYM( marshal, "wl_proxy_marshal" )
	WLSYM( add_listener, "wl_proxy_add_listener" )
	WLSYM( destroy, "wl_proxy_destroy" )
	WLSYM( roundtrip_queue, "wl_display_roundtrip_queue" )
	WLSYM( dispatch_queue_pending, "wl_display_dispatch_queue_pending" )
	WLSYM( prepare_read_queue, "wl_display_prepare_read_queue" )
	WLSYM( read_events, "wl_display_read_events" )
	WLSYM( cancel_read, "wl_display_cancel_read" )
	WLSYM( get_fd, "wl_display_get_fd" )
	WLSYM( flush, "wl_display_flush" )
	WLSYM( pBuffer, "wl_buffer_interface" )
	WLSYM( pCallback, "wl_callback_interface" )
	WLSYM( pRegistry, "wl_registry_interface" )
	WLSYM( pCompositor, "wl_compositor_interface" )
	WLSYM( pRegion, "wl_region_interface" )
	WLSYM( pSurface, "wl_surface_interface" )
#undef WLSYM
	s_AllocTypes[0] = wl.pBuffer; s_ImportTypes[0] = wl.pBuffer; s_AllocedTypes[0] = wl.pBuffer; s_ScanoutTypes[0] = wl.pBuffer;
	s_ExportTypes[0] = &s_ExportedIface; s_ExportTypes[1] = wl.pSurface;
	s_SetExportedTypes[0] = wl.pRegion; s_SetExportedTypes[1] = wl.pRegion;

	t_eglGetProcAddress pGPA = (t_eglGetProcAddress)dlsym( hEGL, "eglGetProcAddress" );
	if ( !pGPA )
		return Fail( "eglGetProcAddress" );
#define EGLSYM( member, name ) *(void **)&egl.member = dlsym( hEGL, name ); if ( !egl.member ) *(void **)&egl.member = pGPA( name ); if ( !egl.member ) return Fail( name );
	EGLSYM( GetError, "eglGetError" )
	EGLSYM( GetDisplay, "eglGetDisplay" )
	EGLSYM( Initialize, "eglInitialize" )
	EGLSYM( ChooseConfig, "eglChooseConfig" )
	EGLSYM( BindAPI, "eglBindAPI" )
	EGLSYM( CreateContext, "eglCreateContext" )
	EGLSYM( MakeCurrent, "eglMakeCurrent" )
	EGLSYM( CreateImage, "eglCreateImageKHR" )
	EGLSYM( CreateSync, "eglCreateSyncKHR" )
	EGLSYM( ClientWaitSync, "eglClientWaitSyncKHR" )
	EGLSYM( DestroySync, "eglDestroySyncKHR" )
#undef EGLSYM
#define GLSYM( member, name ) *(void **)&egl.member = pGPA( name ); if ( !egl.member ) return Fail( name );
	GLSYM( GenRenderbuffers, "glGenRenderbuffers" )
	GLSYM( BindRenderbuffer, "glBindRenderbuffer" )
	GLSYM( ImageTargetRenderbufferStorage, "glEGLImageTargetRenderbufferStorageOES" )
	GLSYM( GenFramebuffers, "glGenFramebuffers" )
	GLSYM( BindFramebuffer, "glBindFramebuffer" )
	GLSYM( FramebufferRenderbuffer, "glFramebufferRenderbuffer" )
	GLSYM( CheckFramebufferStatus, "glCheckFramebufferStatus" )
	GLSYM( ClearColor, "glClearColor" )
	GLSYM( Clear, "glClear" )
	GLSYM( Flush, "glFlush" )
	GLSYM( Viewport, "glViewport" )
#undef GLSYM

	// Wayland display + surface from SDL. SDL_SysWMinfo: version (3 bytes), subsystem, then for Wayland
	// { wl_display *, wl_surface *, ... }; spelled out because the SDL header only declares the Wayland member with
	// SDL_VIDEO_DRIVER_WAYLAND (glmgr.cpp uses the same layout)
	struct { unsigned char major, minor, patch, pad; int subsystem; void *display; void *surface; char rest[112]; } info;
	memset( &info, 0, sizeof( info ) );
	info.major = 2; info.minor = 0; info.patch = 6;
	if ( !SDL_GetWindowWMInfo( pWindow, (SDL_SysWMinfo *)&info ) || info.subsystem != 6 /* SDL_SYSWM_WAYLAND */ || !info.display || !info.surface )
		return Fail( "SDL Wayland window info" );
	s_pWLDisplay = (wl_display *)info.display;
	s_pQueue = wl.create_queue( s_pWLDisplay );
	s_pSurface = (wl_proxy *)wl.create_wrapper( info.surface );
	wl_proxy *pDisplayWrapper = (wl_proxy *)wl.create_wrapper( s_pWLDisplay );
	if ( !s_pQueue || !s_pSurface || !pDisplayWrapper )
		return Fail( "Wayland queue" );
	wl.set_queue( s_pSurface, s_pQueue );
	wl.set_queue( pDisplayWrapper, s_pQueue );
	wl_proxy *pRegistry = wl.marshal_constructor( pDisplayWrapper, 1 /* get_registry */, wl.pRegistry, NULL );
	wl.add_listener( pRegistry, s_RegistryListener, NULL );
	wl.roundtrip_queue( s_pWLDisplay, s_pQueue );
	if ( !s_pMali )
		return Fail( "wl_mali global" );
	wl.add_listener( s_pMali, s_MaliListener, NULL );
	wl.roundtrip_queue( s_pWLDisplay, s_pQueue );
	s_nW = nW; s_nH = nH;
	for ( int i = 0; i < NBUF; i++ )
	{
		s_Bufs[i].fd = -1;
		s_Bufs[i].state = BUF_FREE;
		s_Bufs[i].pBuffer = wl.marshal_constructor( s_pMali, 0 /* alloc_buffer */, wl.pBuffer, NULL, nW, nH, 0, 0x160bb688u, 0 );
		if ( !s_Bufs[i].pBuffer )
			return Fail( "wl_mali.alloc_buffer" );
		wl.add_listener( s_Bufs[i].pBuffer, s_BufferListener, &s_Bufs[i] );
	}
	wl.roundtrip_queue( s_pWLDisplay, s_pQueue );
	for ( int i = 0; i < NBUF; i++ )
		if ( s_Bufs[i].fd < 0 )
			return Fail( "wl_mali buffer allocation" );

	// EGL: default display, surfaceless GLES 3 context
	s_pDpy = egl.GetDisplay( NULL );
	if ( !s_pDpy || !egl.Initialize( s_pDpy, NULL, NULL ) )
		return Fail( "eglInitialize" );
	const int nCfgAttr[] = { 0x3040 /* EGL_RENDERABLE_TYPE */, 0x40 /* EGL_OPENGL_ES3_BIT */, 0x3038 };
	void *pCfg = NULL;
	int nCfgs = 0;
	if ( !egl.ChooseConfig( s_pDpy, nCfgAttr, &pCfg, 1, &nCfgs ) || nCfgs < 1 )
		return Fail( "eglChooseConfig" );
	egl.BindAPI( 0x30A0 /* EGL_OPENGL_ES_API */ );
	const int nCtxAttr[] = { 0x3098 /* EGL_CONTEXT_CLIENT_VERSION */, 3, 0x3038 };
	s_pCtx = egl.CreateContext( s_pDpy, pCfg, NULL, nCtxAttr );
	if ( !s_pCtx || !egl.MakeCurrent( s_pDpy, NULL, NULL, s_pCtx ) )
		return Fail( "surfaceless context" );

	// compositor buffers -> sRGB render targets (the engine's back buffer is sRGB; sRGB -> sRGB blits copy exactly)
	for ( int i = 0; i < NBUF; i++ )
	{
		const unsigned long long nMod = 0x0800000000000041ull;	// AFBC 16x16 | SPARSE (the only layout that displays correctly)
		const int nAttr[] = { 0x3057 /* EGL_WIDTH */, nW, 0x3056 /* EGL_HEIGHT */, nH,
			0x3271 /* EGL_LINUX_DRM_FOURCC_EXT */, 0x34324241 /* AB24 */,
			0x3272 /* PLANE0_FD */, s_Bufs[i].fd, 0x3273 /* PLANE0_OFFSET */, 0, 0x3274 /* PLANE0_PITCH */, s_Bufs[i].stride,
			0x3443 /* PLANE0_MODIFIER_LO */, (int)( nMod & 0xffffffffu ), 0x3444 /* PLANE0_MODIFIER_HI */, (int)( nMod >> 32 ),
			0x309D /* EGL_GL_COLORSPACE_KHR */, 0x3089 /* EGL_GL_COLORSPACE_SRGB_KHR */, 0x3038 };
		s_Bufs[i].pImage = egl.CreateImage( s_pDpy, NULL, 0x3270 /* EGL_LINUX_DMA_BUF_EXT */, NULL, nAttr );
		if ( !s_Bufs[i].pImage )
			return Fail( "eglCreateImage (dma-buf)" );
		egl.GenRenderbuffers( 1, &s_Bufs[i].rb );
		egl.BindRenderbuffer( 0x8D41 /* GL_RENDERBUFFER */, s_Bufs[i].rb );
		egl.ImageTargetRenderbufferStorage( 0x8D41, s_Bufs[i].pImage );
		egl.GenFramebuffers( 1, &s_Bufs[i].fbo );
		egl.BindFramebuffer( 0x8D40 /* GL_FRAMEBUFFER */, s_Bufs[i].fbo );
		egl.FramebufferRenderbuffer( 0x8D40, 0x8CE0 /* COLOR_ATTACHMENT0 */, 0x8D41, s_Bufs[i].rb );
		if ( egl.CheckFramebufferStatus( 0x8D40 ) != 0x8CD5 /* COMPLETE */ )
			return Fail( "dma-buf framebuffer" );
		// opaque black (the compositor blends by alpha)
		egl.Viewport( 0, 0, nW, nH );
		egl.ClearColor( 0, 0, 0, 1 );
		egl.Clear( 0x4000 );
	}
	egl.BindFramebuffer( 0x8D40, 0 );
	s_nCurrent = 0;
	s_Bufs[0].state = BUF_RENDER;
	g_nWebOSWinFBO = s_Bufs[0].fbo;
	s_nWakeFd = eventfd( 0, EFD_NONBLOCK );
	pthread_t th;
	if ( pthread_create( &th, NULL, &PresentThread, NULL ) != 0 )
		return Fail( "present thread" );
	s_bOn = true;
	printf( "WEBOS wl_mali: %dx%d, %d compositor buffers (AFBC, sRGB), surfaceless context, present thread\n", nW, nH, NBUF );
	return true;
}

static void Wake()
{
	uint64_t v = 1;
	if ( write( s_nWakeFd, &v, sizeof( v ) ) < 0 ) {}
}

// GL thread (or the thread that owns the context), after the frame was copied into framebuffer 0
static void Present()
{
	if ( !s_bOn || s_nCurrent < 0 )
		return;
	void *pSync = egl.CreateSync( s_pDpy, 0x30F9 /* EGL_SYNC_FENCE_KHR */, NULL );
	egl.Flush();
	pthread_mutex_lock( &s_Mutex );
	// queue the frame for the present thread
	s_Bufs[s_nCurrent].state = BUF_QUEUED;
	s_Queue[( s_nQueueHead + s_nQueueCount ) % NBUF] = s_nCurrent;
	s_QueueSync[( s_nQueueHead + s_nQueueCount ) % NBUF] = pSync;
	s_nQueueCount++;
	pthread_mutex_unlock( &s_Mutex );
	Wake();
	// next target: a buffer the compositor has released (waits only when every buffer is queued or on screen)
	const double flWait = Plat_FloatTime();
	pthread_mutex_lock( &s_Mutex );
	g_flWebOSWLMWait[3] = (float)s_nQueueCount;
	int n = -1;
	for ( ;; )
	{
		for ( int i = 0; i < NBUF && n < 0; i++ )
			if ( s_Bufs[i].state == BUF_FREE )
				n = i;
		if ( n >= 0 )
			break;
		pthread_cond_wait( &s_Cond, &s_Mutex );
	}
	s_Bufs[n].state = BUF_RENDER;
	s_nCurrent = n;
	pthread_mutex_unlock( &s_Mutex );
	g_flWebOSWLMWait[0] = (float)( ( Plat_FloatTime() - flWait ) * 1000.0 );
	g_nWebOSWinFBO = s_Bufs[n].fbo;
}

static bool MakeCurrent( void *pCtx )
{
	return egl.MakeCurrent( s_pDpy, NULL, NULL, pCtx ) != 0;
}

// ---- exported video window (tier0 g_pfnWebOSCreateVideoWindow / g_pfnWebOSDestroyVideoWindow) ----
// Its events go to a queue of their own, which only the main thread dispatches (roundtrips), so the present thread
// never sees them. One window at a time.
static wl_event_queue *s_pExportQueue = NULL;
static wl_proxy *s_pForeignOnQueue = NULL, *s_pExported = NULL;
static char s_szVideoWindow[64];

static void OnWindowIdAssigned( void *, wl_proxy *, const char *pId, uint32_t )
{
	snprintf( s_szVideoWindow, sizeof( s_szVideoWindow ), "%s", pId ? pId : "" );
}
static void ( *s_ExportedListener[1] )( void ) = { (void (*)( void ))&OnWindowIdAssigned };

static wl_proxy *Region( int nW, int nH )
{
	wl_proxy *pRegion = wl.marshal_constructor( s_pCompositor, 1 /* create_region */, wl.pRegion, NULL );
	if ( pRegion )
		wl.marshal( pRegion, 1 /* add */, 0, 0, nW, nH );
	return pRegion;
}

static void DestroyVideoWindow( const char * )
{
	if ( !s_pExported )
		return;
	wl.marshal( s_pExported, 0 /* destroy */ );
	wl.destroy( s_pExported );
	s_pExported = NULL;
	s_szVideoWindow[0] = 0;
	wl.flush( s_pWLDisplay );
}

// main thread: a VIDEO exported window over the whole game surface showing the whole nVideoW x nVideoH picture.
// Returns the compositor's window id (valid until DestroyVideoWindow), NULL on failure.
static const char *CreateVideoWindow( int nVideoW, int nVideoH )
{
	if ( !s_bOn || !s_pForeign || !s_pCompositor )
	{
		printf( "WEBOS wl_mali: no video window (compositor offers no %s)\n", s_pForeign ? "wl_compositor" : "wl_webos_foreign" );
		return NULL;
	}
	DestroyVideoWindow( NULL );
	if ( !s_pExportQueue )
	{
		s_pExportQueue = wl.create_queue( s_pWLDisplay );
		s_pForeignOnQueue = s_pExportQueue ? (wl_proxy *)wl.create_wrapper( s_pForeign ) : NULL;
		if ( !s_pForeignOnQueue )
		{
			printf( "WEBOS wl_mali: no video window (Wayland queue)\n" );
			return NULL;
		}
		wl.set_queue( s_pForeignOnQueue, s_pExportQueue );
	}
	s_szVideoWindow[0] = 0;
	s_pExported = wl.marshal_constructor( s_pForeignOnQueue, 1 /* export_element */, &s_ExportedIface, NULL, s_pSurface, 0u /* video_object */ );
	if ( !s_pExported )
	{
		printf( "WEBOS wl_mali: no video window (export_element)\n" );
		return NULL;
	}
	wl.add_listener( s_pExported, s_ExportedListener, NULL );
	for ( int i = 0; i < 5 && !s_szVideoWindow[0]; i++ )
		if ( wl.roundtrip_queue( s_pWLDisplay, s_pExportQueue ) < 0 )
			break;
	if ( !s_szVideoWindow[0] )
	{
		printf( "WEBOS wl_mali: no video window (no window id from the compositor)\n" );
		DestroyVideoWindow( NULL );
		return NULL;
	}
	// source: the whole video picture; destination: the whole surface (surface coordinates)
	wl_proxy *pSrc = Region( nVideoW, nVideoH ), *pDst = Region( s_nW, s_nH );
	if ( pSrc && pDst )
		wl.marshal( s_pExported, 1 /* set_exported_window */, pSrc, pDst );
	wl_proxy *pRegions[2] = { pSrc, pDst };
	for ( int i = 0; i < 2; i++ )
		if ( pRegions[i] )
		{
			wl.marshal( pRegions[i], 0 /* destroy */ );
			wl.destroy( pRegions[i] );
		}
	if ( !pSrc || !pDst )
	{
		printf( "WEBOS wl_mali: no video window (wl_region)\n" );
		DestroyVideoWindow( NULL );
		return NULL;
	}
	wl.roundtrip_queue( s_pWLDisplay, s_pExportQueue );	// the compositor has the region before the video starts
	return s_szVideoWindow;
}
} // namespace WebOSWLM
