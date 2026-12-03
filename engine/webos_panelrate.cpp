//========= webOS: panel refresh rate =========================================================================//
//
// The TV's timing follows the last video played: after live TV the panel runs in the 50 Hz family, after a 60 fps
// video in the 60 Hz family. LG's display interrupt (osd_irq in /proc/interrupts, readable without root) runs at the
// panel's refresh, twice the family's rate on the CX (120 / 100 Hz). webos_panel_hz is applied at start-up (under
// the start-up picture) and on change:
//  1. a worker measures the osd_irq rate (0.4 s);
//  2. if the family is not the requested one (50 Hz for 50 and 100, else 60 Hz), a short black clip at the family's
//     rate (webos_clipgen.h, /tmp/webos_panel_<N>.mp4) is played through the media server into an exported VIDEO
//     window of the game's surface (under the game's opaque picture, so nothing shows; the timing stays after the
//     clip), and the rate is measured again; one more clip if it is still wrong;
//  3. the graphics plane's flip divider: 1 (a flip on every panel refresh) above the family's rate, else 2.
// Results: g_nWebOSPanelHz = the family's rate, g_nWebOSFlipHz = the flip rate at divider 1 (host.cpp's frame-time
// snap). Without an osd_irq line (other models) the clip is played unconfirmed and the divider stays 2.
//
// Frame pacing: webos_fps_target caps the frame rate on the plane's flip grid (wl_mali: the present thread, tier0
// g_flWebOSPresentPacing; otherwise the engine's frame limiter, WebOS_FpsLimit). host.cpp's frame-time snap uses the
// flip slot and the cap (g_nWebOSFlipHz, g_flWebOSFpsCap).
//
// Main thread: requests, the divider and the video window (made by the wl_mali presentation, tier0
// g_pfnWebOSCreateVideoWindow, or else by SDL). A detached worker writes and plays the clip and measures.
//
//=============================================================================================================//
#ifdef PLATFORM_WEBOS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <dlfcn.h>
#include <spawn.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <poll.h>
#include <signal.h>
#include "SDL.h"
#include "tier0/platform.h"
#include "tier0/icommandline.h"
#include "tier1/convar.h"
#include "tier1/strtools.h"
#include "appframework/ilaunchermgr.h"
#include "webos_clipgen.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

int g_nWebOSPanelHz = 0;	// the panel's family (60 or 50) as measured from osd_irq, 0 = not confirmed
int g_nWebOSFlipHz = 0;		// graphics plane flips per second while its divider is 1 (the osd_irq rate), 0 = divider 2 / unknown
float g_flWebOSFpsCap = 0;	// frame rate cap below the plane's flip rate (webos_fps_target, fps_max), 0 = none

static void WebOS_PanelHzChanged( IConVar *pVar, const char *pOldValue, float flOldValue );
static ConVar webos_panel_hz( "webos_panel_hz", "max", 0,
	"Panel refresh rate: max = the 60 Hz family with a flip on every panel refresh (120 Hz on the CX; 60 without root), "
	"or 50, 60, 100, 120 (50 and 100 = the 50 Hz family; above 50 / 60 needs root), 0 = leave the TV's timing alone.",
	WebOS_PanelHzChanged );

static ConVar webos_fps_target( "webos_fps_target", "0", 0,
	"Frame rate cap on the graphics plane's flip grid, e.g. 60 or 90 (0 = as fast as the plane flips). A lower fps_max also caps it." );

enum { PANEL_HZ_MAX = -1 };
static bool s_bStarted = false;		// start-up request made; later changes apply at once
static int s_nRequest = 0;			// the request being applied or applied last (Hz, PANEL_HZ_MAX, 0 = off)
static bool s_bPending = false;		// a request made while a worker ran (s_nPendingHz), applied after it
static int s_nPendingHz = 0;
static int s_nClips = 0;			// clips played for the current request
static bool s_bJob = false;			// a worker is running
static char s_szWindow[64];			// video window of the running clip, "" = none
static int s_nJobDone = 0, s_nJobOsdHz = 0;	// worker result (atomic): done, osd_irq rate (see WebOS_OsdIrqHz)

//-----------------------------------------------------------------------------
// video window
//-----------------------------------------------------------------------------
// the SDK's SDL headers are not the webOS SDL's; its webOS functions are looked up
typedef const char *( *SDLCreateExportedWindowFn )( int type );
typedef SDL_bool ( *SDLSetExportedWindowFn )( const char *windowId, SDL_Rect *src, SDL_Rect *dst );
typedef void ( *SDLDestroyExportedWindowFn )( const char *windowId );
static SDLDestroyExportedWindowFn s_pSDLDestroy = NULL;

// SDL: exported window of the SDL (GL) window; source = the whole video, destination = the whole window (window
// coordinates, which the compositor scales to the panel)
static const char *WebOS_SDLVideoWindow()
{
	static SDLCreateExportedWindowFn s_pCreate = (SDLCreateExportedWindowFn)dlsym( RTLD_DEFAULT, "SDL_webOSCreateExportedWindow" );
	static SDLSetExportedWindowFn s_pSet = (SDLSetExportedWindowFn)dlsym( RTLD_DEFAULT, "SDL_webOSSetExportedWindow" );
	s_pSDLDestroy = (SDLDestroyExportedWindowFn)dlsym( RTLD_DEFAULT, "SDL_webOSDestroyExportedWindow" );
	if ( !s_pCreate || !s_pSet || !s_pSDLDestroy )
	{
		printf( "WEBOS panel hz: no video window (this SDL has no exported windows)\n" );
		return NULL;
	}
	SDL_Window *pWindow = g_pLauncherMgr ? (SDL_Window *)g_pLauncherMgr->GetWindowRef() : NULL;
	int nW = 0, nH = 0;
	if ( pWindow )
		SDL_GetWindowSize( pWindow, &nW, &nH );
	if ( nW <= 0 || nH <= 0 )
	{
		printf( "WEBOS panel hz: no video window (no game window)\n" );
		return NULL;
	}
	const char *pId = s_pCreate( 0 /* SDL_WEBOS_EXPORTED_WINDOW_TYPE_VIDEO */ );
	if ( !pId )
	{
		printf( "WEBOS panel hz: no video window (%s)\n", SDL_GetError() );
		return NULL;
	}
	SDL_Rect src = { 0, 0, WebOSClip::WIDTH, WebOSClip::HEIGHT }, dst = { 0, 0, nW, nH };
	if ( !s_pSet( pId, &src, &dst ) )
	{
		printf( "WEBOS panel hz: video window region not set (%s)\n", SDL_GetError() );
		s_pSDLDestroy( pId );
		return NULL;
	}
	return pId;
}

static void WebOS_DestroyVideoWindow()
{
	if ( !s_szWindow[0] )
		return;
	if ( g_pfnWebOSDestroyVideoWindow )
		g_pfnWebOSDestroyVideoWindow( s_szWindow );
	else if ( s_pSDLDestroy )
		s_pSDLDestroy( s_szWindow );
	s_szWindow[0] = 0;
}

//-----------------------------------------------------------------------------
// worker: clip file, load / play / unload through the media server, osd_irq rate
//-----------------------------------------------------------------------------
// runs a luna call (luna-send as root, luna-send-pub in the dev-mode jail); its reply on one line in pOut.
// The tool is spawned without LD_PRELOAD / LD_LIBRARY_PATH: with the optional libmali bundle (rootrun.sh) they point
// at its own C library, which system tools cannot run with.
extern char **environ;
static void WebOS_Luna( const char *pUri, const char *pJson, char *pOut, int nOut )
{
	pOut[0] = 0;
	char *envp[256];
	int nEnv = 0;
	for ( char **e = environ; *e && nEnv < 255; e++ )
		if ( strncmp( *e, "LD_PRELOAD=", 11 ) && strncmp( *e, "LD_LIBRARY_PATH=", 16 ) )
			envp[nEnv++] = *e;
	envp[nEnv] = NULL;
	const char *pTool = getuid() == 0 ? "/usr/bin/luna-send" : "/usr/bin/luna-send-pub";
	char *argv[] = { (char *)pTool, (char *)"-n", (char *)"1", (char *)pUri, (char *)pJson, NULL };
	int fd[2];
	if ( pipe( fd ) != 0 )
	{
		V_strncpy( pOut, "pipe failed", nOut );
		return;
	}
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init( &fa );
	posix_spawn_file_actions_addopen( &fa, 0, "/dev/null", O_RDONLY, 0 );
	posix_spawn_file_actions_adddup2( &fa, fd[1], 1 );
	posix_spawn_file_actions_adddup2( &fa, fd[1], 2 );
	posix_spawn_file_actions_addclose( &fa, fd[0] );
	posix_spawn_file_actions_addclose( &fa, fd[1] );
	pid_t pid;
	const int err = posix_spawn( &pid, pTool, &fa, NULL, argv, envp );
	posix_spawn_file_actions_destroy( &fa );
	close( fd[1] );
	if ( err == 0 )
	{
		// a service that never answers must not hold the worker for ever: give up 10 s after the last output
		int n = 0, r;
		struct pollfd pfd = { fd[0], POLLIN, 0 };
		while ( n < nOut - 1 )
		{
			if ( poll( &pfd, 1, 10000 ) <= 0 )
			{
				kill( pid, SIGKILL );
				n = V_snprintf( pOut, nOut, "no reply from %s", pUri );
				break;
			}
			if ( ( r = (int)read( fd[0], pOut + n, nOut - 1 - n ) ) <= 0 )
				break;
			n += r;
		}
		pOut[n] = 0;
		waitpid( pid, NULL, 0 );
	}
	else
		V_snprintf( pOut, nOut, "cannot run %s (%d)", pTool, err );
	close( fd[0] );
	for ( char *c = pOut; *c; c++ )
		if ( *c == '\n' || *c == '\r' )
			*c = ' ';
}

// "returnValue": true in a luna reply
static bool WebOS_LunaOk( const char *pReply )
{
	const char *p = strstr( pReply, "\"returnValue\"" );
	if ( !p )
		return false;
	p += 13;
	while ( *p == ' ' || *p == ':' )
		p++;
	return !strncmp( p, "true", 4 );
}

// plays the nHz clip into video window pWindow; returns when it is over
static void WebOS_PlayClip( int nHz, const char *pWindow )
{
	char szFile[64], json[512], out[512], szMedia[64] = "";
	V_snprintf( szFile, sizeof( szFile ), "/tmp/webos_panel_%d.mp4", nHz );
	float flSeconds = 0.0f;
	if ( !WebOSClip::Write( szFile, nHz, &flSeconds ) )
	{
		printf( "WEBOS panel hz: cannot write %s\n", szFile );
		return;
	}
	V_snprintf( json, sizeof( json ), "{\"uri\":\"file://%s\",\"type\":\"media\",\"payload\":{\"option\":{\"appId\":\"org.sourceengine.portal\",\"windowId\":\"%s\"}}}",
		szFile, pWindow );
	WebOS_Luna( "luna://com.webos.media/load", json, out, sizeof( out ) );
	const char *pId = WebOS_LunaOk( out ) ? strstr( out, "\"mediaId\"" ) : NULL;
	if ( pId && ( pId = strchr( pId + 9, '"' ) ) != NULL )
		sscanf( pId + 1, "%63[^\"]", szMedia );
	if ( !szMedia[0] )
	{
		printf( "WEBOS panel hz: load failed: %s\n", out );
		return;
	}
	V_snprintf( json, sizeof( json ), "{\"mediaId\":\"%s\"}", szMedia );
	WebOS_Luna( "luna://com.webos.media/play", json, out, sizeof( out ) );
	const bool bPlayed = WebOS_LunaOk( out );
	if ( bPlayed )
		usleep( (useconds_t)( ( flSeconds + 0.5f ) * 1e6f ) );
	else
		printf( "WEBOS panel hz: play failed: %s\n", out );
	WebOS_Luna( "luna://com.webos.media/unload", json, out, sizeof( out ) );
	if ( !WebOS_LunaOk( out ) )
		printf( "WEBOS panel hz: unload failed: %s\n", out );
	if ( bPlayed )
		printf( "WEBOS panel hz: %d fps clip played (%.2f s, media %s)\n", nHz, flSeconds, szMedia );
}

// osd_irq interrupts so far (all CPUs), -1 = none listed
static long long WebOS_OsdIrqCount()
{
	FILE *f = fopen( "/proc/interrupts", "r" );
	if ( !f )
		return -1;
	char ln[512];
	long long n = -1;
	while ( n < 0 && fgets( ln, sizeof( ln ), f ) )
	{
		const char *p = strchr( ln, ':' );
		if ( !p || !strstr( p, "osd_irq" ) )
			continue;
		n = 0;
		for ( p++; ; )
		{
			while ( *p == ' ' || *p == '\t' )
				p++;
			if ( *p < '0' || *p > '9' )
				break;
			char *pEnd;
			n += strtoll( p, &pEnd, 10 );
			p = pEnd;
		}
	}
	fclose( f );
	return n;
}

// the first count after nFrom and when it was seen (polled every 0.5 ms, at most 50 ms)
static long long WebOS_OsdIrqEdge( long long nFrom, double *pflAt )
{
	long long n = nFrom;
	for ( int i = 0; i < 100 && n == nFrom; i++ )
	{
		usleep( 500 );
		n = WebOS_OsdIrqCount();
	}
	*pflAt = Plat_FloatTime();
	return n;
}

// osd_irq rate from two count changes about 0.4 s apart (read-only); -1 = no osd_irq line, 0 = not measured
static int WebOS_OsdIrqHz()
{
	const long long n = WebOS_OsdIrqCount();
	if ( n < 0 )
		return -1;
	double t0, t1;
	const long long n0 = WebOS_OsdIrqEdge( n, &t0 );
	usleep( 400000 );
	const long long n1 = WebOS_OsdIrqEdge( WebOS_OsdIrqCount(), &t1 );
	return ( n0 >= 0 && n1 > n0 && t1 > t0 ) ? (int)( ( n1 - n0 ) / ( t1 - t0 ) + 0.5 ) : 0;
}

struct PanelHzJob_t
{
	int nClipHz;	// 0 = measure only
	char szWindow[64];
};

static void *WebOS_PanelHzThread( void *pArg )
{
	PanelHzJob_t *pJob = (PanelHzJob_t *)pArg;
	if ( pJob->nClipHz )
		WebOS_PlayClip( pJob->nClipHz, pJob->szWindow );
	delete pJob;
	__atomic_store_n( &s_nJobOsdHz, WebOS_OsdIrqHz(), __ATOMIC_RELAXED );
	__atomic_store_n( &s_nJobDone, 1, __ATOMIC_RELEASE );
	return NULL;
}

//-----------------------------------------------------------------------------
// graphics plane flip divider
//-----------------------------------------------------------------------------
// LG's lg1k driver releases a graphics plane (fb0) flip on every 2nd osd_irq, so the plane flips at the family's rate;
// at 1 it flips on every panel refresh. Root only; RAM only (the driver sets 2 at probe). Only 1 and 2 are ever
// written, each only over the other: 0 panics the kernel, negative values stop vsync. The game puts back the 2 it
// replaced when the request no longer wants 1, in the background, at quit (Host_Shutdown) and at exit; rootrun.sh
// does it after the game ends (crashes, kills).
static const char s_szDivider[] = "/sys/module/lg1k/parameters/fbdev_vsync_cnt_on_flip";
static int s_nDivider = 0;			// the divider as last read (1, 2), 0 = unknown
static bool s_bDividerOurs = false;	// the game wrote the 1 (and puts 2 back)
static bool s_bWantOne = false;		// the applied request wants divider 1
static bool s_bHidden = false;		// the game is in the background
static int s_nOsdFlipHz = 0;		// the osd_irq rate of the applied request (flips per second at divider 1), 0 = unknown

// the divider, 1 or 2; 0 = unreadable or any other value. Syscalls only.
static int WebOS_DividerRead()
{
	const int fd = open( s_szDivider, O_RDONLY );
	if ( fd < 0 )
		return 0;
	char sz[16];
	const int n = (int)read( fd, sz, sizeof( sz ) - 1 );
	close( fd );
	if ( n < 1 || ( sz[0] != '1' && sz[0] != '2' ) || ( n > 1 && sz[1] != '\n' ) )
		return 0;
	return sz[0] - '0';
}

// writes nTo (1 or 2) when the divider reads the other one; true when it then reads nTo
static bool WebOS_DividerSwap( int nTo )
{
	if ( ( nTo != 1 && nTo != 2 ) || WebOS_DividerRead() != 3 - nTo )
		return false;
	const int fd = open( s_szDivider, O_WRONLY );
	if ( fd < 0 )
		return false;
	const char sz[2] = { (char)( '0' + nTo ), '\n' };
	const bool bWritten = write( fd, sz, 2 ) == 2;
	close( fd );
	return bWritten && WebOS_DividerRead() == nTo;
}

void WebOS_PanelHzShutdown();

// the divider for s_bWantOne and s_bHidden: 1 written over a 2, 2 put back over the game's own 1. A 1 the game did
// not write is left alone (and its flip rate used). pWhy: log a change from a known value, e.g. "background"
static void WebOS_DividerSync( const char *pWhy )
{
	const int nWas = s_nDivider;
	if ( s_bWantOne && !s_bHidden )
	{
		if ( !s_bDividerOurs && WebOS_DividerSwap( 1 ) )
		{
			s_bDividerOurs = true;
			static bool s_bAtExit = false;
			if ( !s_bAtExit )
				s_bAtExit = atexit( WebOS_PanelHzShutdown ) == 0;
		}
	}
	else if ( s_bDividerOurs )
	{
		s_bDividerOurs = false;
		if ( !WebOS_DividerSwap( 2 ) )
			printf( "WEBOS panel hz: flip divider not put back to 2 (reads %d)\n", WebOS_DividerRead() );
	}
	s_nDivider = WebOS_DividerRead();
	g_nWebOSFlipHz = s_nDivider == 1 ? s_nOsdFlipHz : 0;
	if ( pWhy && nWas && s_nDivider != nWas )
		printf( "WEBOS panel hz: flip divider %d (%s)\n", s_nDivider, pWhy );
}

// host.cpp Host_Shutdown (menu Quit) and atexit
void WebOS_PanelHzShutdown()
{
	s_bWantOne = false;
	WebOS_DividerSync( "quit" );
}

// sys_engine.cpp CEngine::Frame: the app went to the background (Home, another input, screensaver) or came back.
// The timing is not checked again on return.
void WebOS_PanelHzForeground( bool bForeground )
{
	s_bHidden = !bForeground;
	WebOS_DividerSync( bForeground ? "foreground" : "background" );
}

//-----------------------------------------------------------------------------
// requests (main thread)
//-----------------------------------------------------------------------------
// the family a request asks for: 50 Hz for 50 and 100, else 60 Hz
static int WebOS_WantFamily( int nHz )
{
	return ( nHz == 50 || nHz == 100 ) ? 50 : 60;
}

// the family (60 or 50 Hz) of an osd_irq rate: a whole multiple of it within 3%, *pHz = that multiple; 0 = neither
static int WebOS_OsdFamily( int nOsdHz, int *pHz )
{
	for ( int nBase = 60; nBase >= 50; nBase -= 10 )
	{
		const int nHz = ( nOsdHz + nBase / 2 ) / nBase * nBase;
		if ( nHz > 0 && abs( nOsdHz - nHz ) * 33 <= nHz )
		{
			*pHz = nHz;
			return nBase;
		}
	}
	*pHz = 0;
	return 0;
}

// a worker plays a clip at nClipHz (0 = none), then measures the osd_irq rate; false = not started
static bool WebOS_StartJob( int nClipHz )
{
	PanelHzJob_t *pJob = new PanelHzJob_t;
	pJob->nClipHz = nClipHz;
	pJob->szWindow[0] = 0;
	if ( nClipHz )
	{
		const char *pId = g_pfnWebOSCreateVideoWindow ? g_pfnWebOSCreateVideoWindow( WebOSClip::WIDTH, WebOSClip::HEIGHT ) : WebOS_SDLVideoWindow();
		if ( !pId )
		{
			delete pJob;
			return false;
		}
		V_strncpy( s_szWindow, pId, sizeof( s_szWindow ) );
		V_strncpy( pJob->szWindow, pId, sizeof( pJob->szWindow ) );
		s_nClips++;
	}
	__atomic_store_n( &s_nJobDone, 0, __ATOMIC_RELAXED );
	pthread_t thread;
	if ( pthread_create( &thread, NULL, WebOS_PanelHzThread, pJob ) != 0 )
	{
		printf( "WEBOS panel hz: no worker thread\n" );
		delete pJob;
		WebOS_DestroyVideoWindow();
		return false;
	}
	pthread_detach( thread );
	s_bJob = true;
	return true;
}

// the request's result from the last osd_irq rate: family, divider, one log line
static void WebOS_PanelHzFinish( int nOsdHz )
{
	const int nWant = WebOS_WantFamily( s_nRequest );
	const int nFamily = nOsdHz > 0 ? WebOS_OsdFamily( nOsdHz, &s_nOsdFlipHz ) : 0;
	g_nWebOSPanelHz = nFamily;
	if ( !nFamily )
	{
		s_nOsdFlipHz = 0;
		s_bWantOne = false;
		WebOS_DividerSync( NULL );
		printf( "WEBOS panel hz: %d Hz family not confirmed (clips played: %d, osd_irq %s; flip divider %d)\n",
			nWant, s_nClips, nOsdHz < 0 ? "not listed" : "rate unknown", s_nDivider );
		return;
	}
	s_bWantOne = s_nRequest == PANEL_HZ_MAX ? getuid() == 0 : s_nRequest > nWant;
	WebOS_DividerSync( NULL );
	printf( "WEBOS panel hz: %d Hz (%d Hz family, %s, flip divider %d)%s%s\n", g_nWebOSFlipHz ? g_nWebOSFlipHz : nFamily,
		nFamily, s_nClips == 0 ? "no clip needed" : ( s_nClips == 1 ? "1 clip" : "2 clips" ), s_nDivider, nFamily != nWant ? " - requested family not reached" : "",
		s_bWantOne && s_nDivider != 1 ? ( getuid() ? " - divider 1 needs root" : " - divider 1 not set" ) : "" );
}

// after each measurement: another clip while the family is wrong (two at most; one without osd_irq), else the result
static void WebOS_PanelHzMeasured( int nOsdHz )
{
	const int nWant = WebOS_WantFamily( s_nRequest );
	int nHz;
	if ( ( nOsdHz <= 0 || WebOS_OsdFamily( nOsdHz, &nHz ) != nWant ) && s_nClips < ( nOsdHz < 0 ? 1 : 2 ) && WebOS_StartJob( nWant ) )
		return;
	WebOS_PanelHzFinish( nOsdHz );
}

static void WebOS_PanelHzRequest( int nHz )
{
	if ( s_bJob )
	{
		s_bPending = true;
		s_nPendingHz = nHz;
		return;
	}
	s_nRequest = nHz;
	s_nClips = 0;
	if ( !nHz )
	{
		printf( "WEBOS panel hz: off, the TV's timing is left alone\n" );
		s_bWantOne = false;
		WebOS_DividerSync( NULL );
	}
	else if ( !WebOS_StartJob( 0 ) )
		WebOS_PanelHzFinish( 0 );
}

// "max" = PANEL_HZ_MAX, a number of Hz, 0 = off (also for anything else)
static int WebOS_PanelHzParse( const char *pValue )
{
	if ( !V_stricmp( pValue, "max" ) )
		return PANEL_HZ_MAX;
	const int nHz = atoi( pValue );
	return nHz > 0 ? nHz : 0;
}

static void WebOS_PanelHzChanged( IConVar *, const char *, float )
{
	const int nHz = WebOS_PanelHzParse( webos_panel_hz.GetString() );
	if ( s_bStarted && nHz != ( s_bPending ? s_nPendingHz : s_nRequest ) )
		WebOS_PanelHzRequest( nHz );
}

// once the game window shows the start-up picture (sys_getmodes.cpp), else at the first frame. A +webos_panel_hz
// on the command line runs as a command only later, so its value is read here (that later change then does nothing).
void WebOS_PanelHzStart()
{
	if ( s_bStarted )
		return;
	s_bStarted = true;
	WebOS_PanelHzRequest( WebOS_PanelHzParse( CommandLine()->ParmValue( "+webos_panel_hz", webos_panel_hz.GetString() ) ) );
}

//-----------------------------------------------------------------------------
// frame pacing
//-----------------------------------------------------------------------------
// slot = one flip of the graphics plane: the osd_irq rate at divider 1, else the confirmed panel rate, else 60 Hz.
// The cap (webos_fps_target, or a lower fps_max while a target is set or the divider is 1) counts only below the flip
// rate. wl_mali: the present thread commits on the slot grid at the cap (tier0 g_flWebOSPresentPacing); otherwise the
// engine's frame limiter holds the cap (WebOS_FpsLimit).
extern ConVar fps_max;
static void WebOS_PacingFrame()
{
	const int nPlaneHz = g_nWebOSFlipHz ? g_nWebOSFlipHz : ( g_nWebOSPanelHz ? g_nWebOSPanelHz : 60 );
	float flCap = webos_fps_target.GetFloat() > 0.0f ? webos_fps_target.GetFloat() : 0.0f;
	if ( flCap > 0.0f || g_nWebOSFlipHz )
	{
		const float flMax = fps_max.GetFloat();
		if ( flMax > 0.0f && ( flCap == 0.0f || flMax < flCap ) )
			flCap = flMax;
	}
	if ( flCap >= nPlaneHz )
		flCap = 0.0f;
	g_flWebOSPresentPacing[0] = 1.0f / nPlaneHz;
	g_flWebOSPresentPacing[1] = flCap > 0.0f ? 1.0f / flCap : 0.0f;
	static float s_flLogCap = 0.0f;
	static int s_nLogHz = 0;
	if ( flCap != s_flLogCap || ( flCap > 0.0f && nPlaneHz != s_nLogHz ) )
	{
		if ( flCap > 0.0f )
			printf( "WEBOS frame pacing: cap %.4g fps on the %d Hz flip grid (%s)\n", flCap, nPlaneHz, g_nWebOSWinFBO ? "wl_mali present thread" : "engine frame limiter" );
		else
			printf( "WEBOS frame pacing: no cap (%d Hz flips)\n", nPlaneHz );
		s_flLogCap = flCap;
		s_nLogHz = nPlaneHz;
	}
	g_flWebOSFpsCap = flCap;
}

// sys_engine.cpp CEngine::FilterTime: the frame limiter's rate (fps_max, 0 = none) with the cap on the SDL/EGL path
float WebOS_FpsLimit( float flFps )
{
	if ( g_nWebOSWinFBO || g_flWebOSFpsCap <= 0.0f || ( flFps > 0.0f && flFps <= g_flWebOSFpsCap ) )
		return flFps;
	return g_flWebOSFpsCap;
}

// every frame, presented or not (gl_shader.cpp Shader_SwapBuffers)
void WebOS_PanelHzFrame()
{
	if ( !s_bStarted )
		WebOS_PanelHzStart();
	if ( s_bJob && __atomic_load_n( &s_nJobDone, __ATOMIC_ACQUIRE ) )
	{
		s_bJob = false;
		WebOS_DestroyVideoWindow();
		if ( s_bPending )
		{
			s_bPending = false;
			WebOS_PanelHzRequest( s_nPendingHz );
		}
		else
			WebOS_PanelHzMeasured( __atomic_load_n( &s_nJobOsdHz, __ATOMIC_RELAXED ) );
	}
	WebOS_PacingFrame();
}
#endif
