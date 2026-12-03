//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: A redirection tool that allows the DLLs to reside elsewhere.
//
//=====================================================================================//

#if defined( _WIN32 ) && !defined( _X360 )
#include <windows.h>
#include <stdio.h>
#include <assert.h>
#include <direct.h>
#endif
#if defined( _X360 )
#define _XBOX
#include <xtl.h>
#include <xbdm.h>
#include <stdio.h>
#include <assert.h>
#include "xbox\xbox_core.h"
#include "xbox\xbox_launch.h"
#endif
#ifdef POSIX
#include <stdio.h>
#include <stdlib.h>
#include <dlfcn.h>
#include <limits.h>
#include <string.h>
#define MAX_PATH PATH_MAX
#endif

#include "tier0/basetypes.h"

#ifdef WIN32
typedef int (*LauncherMain_t)( HINSTANCE hInstance, HINSTANCE hPrevInstance, 
							  LPSTR lpCmdLine, int nCmdShow );
#elif POSIX
typedef int (*LauncherMain_t)( int argc, char **argv );
#else
#error
#endif

#ifdef WIN32
// hinting the nvidia driver to use the dedicated graphics card in an optimus configuration
// for more info, see: http://developer.download.nvidia.com/devzone/devcenter/gamegraphics/files/OptimusRenderingPolicies.pdf
extern "C" { _declspec( dllexport ) DWORD NvOptimusEnablement = 0x00000001; }

// same thing for AMD GPUs using v13.35 or newer drivers
extern "C" { __declspec( dllexport ) int AmdPowerXpressRequestHighPerformance = 1; }

#endif


//-----------------------------------------------------------------------------
// Purpose: Return the directory where this .exe is running from
// Output : char
//-----------------------------------------------------------------------------
#if !defined( _X360 )

static char *GetBaseDir( const char *pszBuffer )
{
	static char	basedir[ MAX_PATH ];
	char szBuffer[ MAX_PATH ];
	size_t j;
	char *pBuffer = NULL;

	strcpy( szBuffer, pszBuffer );

	pBuffer = strrchr( szBuffer,'\\' );
	if ( pBuffer )
	{
		*(pBuffer+1) = '\0';
	}

	strcpy( basedir, szBuffer );

	j = strlen( basedir );
	if (j > 0)
	{
		if ( ( basedir[ j-1 ] == '\\' ) || 
			 ( basedir[ j-1 ] == '/' ) )
		{
			basedir[ j-1 ] = 0;
		}
	}

	return basedir;
}

#ifdef WIN32

int APIENTRY WinMain( HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow )
{
	// Must add 'bin' to the path....
	char* pPath = getenv("PATH");

	// Use the .EXE name to determine the root directory
	char moduleName[ MAX_PATH ];
	char szBuffer[4096];
	if ( !GetModuleFileName( hInstance, moduleName, MAX_PATH ) )
	{
		MessageBox( 0, "Failed calling GetModuleFileName", "Launcher Error", MB_OK );
		return 0;
	}

	// Get the root directory the .exe is in
	char* pRootDir = GetBaseDir( moduleName );

#ifdef _DEBUG
	int len = 
#endif
	_snprintf( szBuffer, sizeof( szBuffer ), "PATH=%s\\bin\\;%s", pRootDir, pPath );
	szBuffer[sizeof( szBuffer ) - 1] = '\0';
	assert( len < sizeof( szBuffer ) );
	_putenv( szBuffer );

	// Assemble the full path to our "launcher.dll"
	_snprintf( szBuffer, sizeof( szBuffer ), "%s\\bin\\launcher.dll", pRootDir );
	szBuffer[sizeof( szBuffer ) - 1] = '\0';

	// STEAM OK ... filesystem not mounted yet
#if defined(_X360)
	HINSTANCE launcher = LoadLibrary( szBuffer );
#else
	HINSTANCE launcher = LoadLibraryEx( szBuffer, NULL, LOAD_WITH_ALTERED_SEARCH_PATH );
#endif
	if ( !launcher )
	{
		char *pszError;
		FormatMessage(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, GetLastError(), MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), (LPTSTR)&pszError, 0, NULL);

		char szBuf[1024];
		_snprintf(szBuf, sizeof( szBuf ), "Failed to load the launcher DLL:\n\n%s", pszError);
		szBuf[sizeof( szBuf ) - 1] = '\0';
		MessageBox( 0, szBuf, "Launcher Error", MB_OK );

		LocalFree(pszError);
		return 0;
	}

	LauncherMain_t main = (LauncherMain_t)GetProcAddress( launcher, "LauncherMain" );
	return main( hInstance, hPrevInstance, lpCmdLine, nCmdShow );
}

#elif defined (POSIX)

#if defined( LINUX )

#include <fcntl.h>
#include <sys/stat.h>

static bool IsDebuggerPresent( int time )
{
	// Need to get around the __wrap_open() stuff. Just find the open symbol
	// directly and use it...
	typedef int (open_func_t)( const char *pathname, int flags, mode_t mode );
	open_func_t *open_func = (open_func_t *)dlsym( RTLD_NEXT, "open" );

	if ( open_func )
	{
		for ( int i = 0; i < time; i++ )
		{
			int tracerpid = -1;

			int fd = (*open_func)( "/proc/self/status", O_RDONLY, S_IRUSR );
			if (fd >= 0)
			{
				char buf[ 4096 ];
				static const char tracerpid_str[] = "TracerPid:";

				const int len = read( fd, buf, sizeof(buf) - 1 );
				if ( len > 0 )
				{
					buf[ len ] = 0;

					const char *str = strstr( buf, tracerpid_str );
					tracerpid = str ? atoi( str + sizeof( tracerpid_str ) ) : -1;
				}

				close( fd );
			}

			if ( tracerpid > 0 )
				return true;

			sleep( 1 );
		}
	}

	return false;
}

static void WaitForDebuggerConnect( int argc, char *argv[], int time )
{
	for ( int i = 1; i < argc; i++ )
	{
		if ( strstr( argv[i], "-wait_for_debugger" ) )
		{
			printf( "\nArg -wait_for_debugger found.\nWaiting %dsec for debugger...\n", time );
			printf( "  pid = %d\n", getpid() );

			if ( IsDebuggerPresent( time ) )
				printf("Debugger connected...\n\n");

			break;
		}
	}
}

#else

static void WaitForDebuggerConnect( int argc, char *argv[], int time )
{
}

#endif // !LINUX

#if defined(PLATFORM_WEBOS) && defined(__clang__) && defined(__arm__) && defined(PLATFORM_GLIBC)
// clang emits 16-byte-aligned NEON loads/stores for the engine's ALIGN16 types, but 32-bit glibc malloc only
// guarantees 8 bytes. These definitions are exported from the executable (-rdynamic), so every module's malloc/new
// resolves here.
#include <stdint.h>
extern "C" {
void *__libc_memalign( size_t align, size_t size );
void *__libc_realloc( void *p, size_t size );
void __libc_free( void *p );
size_t malloc_usable_size( void *p );

// glibc's memalign always takes the arena lock and bypasses its per-thread cache (8-10% of the main thread), so
// small blocks are recycled through per-thread free lists (16-byte size classes by usable size). A thread's lists
// are not drained when it exits. WEBOS_MALLOC_CACHE=0 turns the lists off (read at the first free).
enum { kCacheClasses = 65, kCacheMaxPerClass = 48 };	// classes 1..64 = 16..1024 bytes
struct AllocCache_t
{
	void *m_pHead[kCacheClasses];
	unsigned short m_nCount[kCacheClasses];
};
static __thread AllocCache_t t_AllocCache;
static int s_nAllocCacheOn = -1;

static inline bool AllocCacheOn()
{
	if ( s_nAllocCacheOn < 0 )
	{
		const char *p = getenv( "WEBOS_MALLOC_CACHE" );
		s_nAllocCacheOn = ( p && p[0] == '0' ) ? 0 : 1;
	}
	return s_nAllocCacheOn != 0;
}

static inline void *AlignedAlloc( size_t size )
{
	if ( size <= 1024 && s_nAllocCacheOn != 0 )
	{
		const unsigned c = size ? ( size + 15 ) >> 4 : 1;
		AllocCache_t &cache = t_AllocCache;
		void *p = cache.m_pHead[c];
		if ( p )
		{
			cache.m_pHead[c] = *(void **)p;
			cache.m_nCount[c]--;
			return p;
		}
		return __libc_memalign( 16, c << 4 );
	}
	return __libc_memalign( 16, size );
}

__attribute__((visibility("default"))) void *malloc( size_t size )
{
	return AlignedAlloc( size );
}

__attribute__((visibility("default"))) void free( void *p )
{
	if ( !p )
		return;
	if ( !( (uintptr_t)p & 15 ) && AllocCacheOn() )
	{
		const size_t c = malloc_usable_size( p ) >> 4;	// the block can serve any request up to c * 16 bytes
		if ( c >= 1 && c < kCacheClasses )
		{
			AllocCache_t &cache = t_AllocCache;
			if ( cache.m_nCount[c] < kCacheMaxPerClass )
			{
				*(void **)p = cache.m_pHead[c];
				cache.m_pHead[c] = p;
				cache.m_nCount[c]++;
				return;
			}
		}
	}
	__libc_free( p );
}

__attribute__((visibility("default"))) void *calloc( size_t n, size_t size )
{
	if ( size && n > (size_t)-1 / size )
		return NULL;
	void *p = AlignedAlloc( n * size );
	if ( p )
		memset( p, 0, n * size );
	return p;
}

__attribute__((visibility("default"))) void *realloc( void *p, size_t size )
{
	void *q = __libc_realloc( p, size );
	if ( q && ( (uintptr_t)q & 15 ) )
	{
		void *r = AlignedAlloc( size );
		if ( !r )
			return q;
		memcpy( r, q, size );
		__libc_free( q );
		q = r;
	}
	return q;
}
}
#endif

#ifdef PLATFORM_WEBOS
#include <sys/stat.h>
#include <glob.h>
#include <unistd.h>

// webOS: the app dir is read-only and holds only binaries (bin/, lib/). Game data (hl2/, portal/, platform/) is
// looked for in $PORTAL_DATA, on USB drives, in the TV's internal storage, in $HOME, then in <app>/data
// (webos/app/portal.sh and rootrun.sh search the same places).
static char s_appDir[PATH_MAX];
static char s_dataDir[PATH_MAX];
static char *s_argv[256];
static char s_cmdline[4096];

static bool WebOS_IsDataDir( const char *dir )
{
	char test[PATH_MAX];
	struct stat st;
	snprintf( test, sizeof(test), "%s/portal/gameinfo.txt", dir );
	return stat( test, &st ) == 0;
}

static bool WebOS_EnvOn( const char *pName )
{
	const char *p = getenv( pName );
	return p && atoi( p ) > 0;
}

// pops up a webOS toast; best effort (a jailed app may not be allowed to), never blocks
static void WebOS_Toast( const char *pJsonMessage )
{
	// "luna-send -n 1" can exit without sending; "-i" always sends but never exits, so it is killed after 3 s
	char cmd[1024];
	snprintf( cmd, sizeof(cmd), "( %s -i luna://com.webos.notification/createToast '{\"sourceId\":\"org.sourceengine.portal\",\"message\":\"%s\"}' "
		"& p=$!; sleep 3; kill $p ) >/dev/null 2>&1 &", getuid() == 0 ? "luna-send" : "luna-send-pub", pJsonMessage );
	if ( system( cmd ) ) {}
}

static const char *s_pszDataPatterns[] = {
	"/tmp/usb/*/*/portal-webos", "/tmp/usb/*/*/Portal", "/tmp/usb/*/*",
	"/media/developer/portal-webos", "/media/internal/portal-webos", "$HOME/portal-webos", NULL };

static bool WebOS_FindDataDir()
{
	const char *env = getenv( "PORTAL_DATA" );
	if ( env && WebOS_IsDataDir( env ) ) { snprintf( s_dataDir, sizeof(s_dataDir), "%s", env ); return true; }

	const char *home = getenv( "HOME" );
	char homeData[PATH_MAX];
	snprintf( homeData, sizeof(homeData), "%s/portal-webos", home && home[0] ? home : "/nonexistent" );

	for ( int i = 0; s_pszDataPatterns[i]; i++ )
	{
		glob_t g;
		const char *pattern = s_pszDataPatterns[i];
		if ( glob( strncmp( pattern, "$HOME/", 6 ) ? pattern : homeData, 0, NULL, &g ) == 0 )
		{
			for ( size_t j = 0; j < g.gl_pathc; j++ )
			{
				if ( WebOS_IsDataDir( g.gl_pathv[j] ) )
				{
					snprintf( s_dataDir, sizeof(s_dataDir), "%s", g.gl_pathv[j] );
					globfree( &g );
					return true;
				}
			}
			globfree( &g );
		}
	}

	snprintf( s_dataDir, sizeof(s_dataDir), "%s/data", s_appDir );
	return WebOS_IsDataDir( s_dataDir );
}

// Crash report in the log: signal, fault address, and pc / lr as module + offset (for addr2line), then the default
// action. Best effort: stdio is not async-signal-safe.
#include <signal.h>
#include <ucontext.h>
#include <sys/syscall.h>
static void WebOS_PrintAddr( const char *pName, void *p )
{
	Dl_info info;
	if ( dladdr( p, &info ) && info.dli_fname )
		fprintf( stdout, " %s %p = %s+0x%lx (%s)", pName, p, info.dli_fname,
			(unsigned long)( (char *)p - (char *)info.dli_fbase ), info.dli_sname ? info.dli_sname : "?" );
	else
		fprintf( stdout, " %s %p", pName, p );
}
static void WebOS_CrashHandler( int nSig, siginfo_t *pInfo, void *pContext )
{
	char szComm[32] = "?";
	{
		char szPath[64];
		snprintf( szPath, sizeof( szPath ), "/proc/self/task/%ld/comm", (long)syscall( SYS_gettid ) );
		FILE *f = fopen( szPath, "r" );
		if ( f )
		{
			if ( fgets( szComm, sizeof( szComm ), f ) )
				szComm[strcspn( szComm, "\n" )] = 0;
			fclose( f );
		}
	}
	fprintf( stdout, "WEBOS crash: signal %d (code %d) at address %p, thread %ld (%s):", nSig, pInfo->si_code, pInfo->si_addr, (long)syscall( SYS_gettid ), szComm );
#if defined( __arm__ )
	const mcontext_t &mc = ( (ucontext_t *)pContext )->uc_mcontext;
	WebOS_PrintAddr( "pc", (void *)mc.arm_pc );
	WebOS_PrintAddr( "lr", (void *)mc.arm_lr );
#endif
	fprintf( stdout, "\n" );
	fflush( stdout );
	signal( nSig, SIG_DFL );
	raise( nSig );
}

static void WebOS_Setup( int &argc, char **&argv )
{
	ssize_t n = readlink( "/proc/self/exe", s_appDir, sizeof(s_appDir) - 1 );
	if ( n <= 0 ) return;
	s_appDir[n] = 0;
	char *slash = strrchr( s_appDir, '/' );
	if ( slash ) *slash = 0;
	// a launcher copy that lives elsewhere (the optional libmali bundle has its own) is told the app dir
	if ( getenv( "WEBOS_APPDIR" ) && getenv( "WEBOS_APPDIR" )[0] )
		snprintf( s_appDir, sizeof( s_appDir ), "%s", getenv( "WEBOS_APPDIR" ) );

	bool bHaveData = WebOS_FindDataDir();

	// Started directly by the app manager inside the devmode jail (a cached appinfo with main=hl2_launcher) and the
	// data is not visible from here: portal.sh asks the Homebrew Channel (rooted TVs) to start us outside.
	if ( !bHaveData && getuid() != 0 && !getenv( "PORTAL_STUB" ) )
	{
		char stub[PATH_MAX];
		snprintf( stub, sizeof(stub), "%s/portal.sh", s_appDir );
		setenv( "PORTAL_STUB", "1", 1 );
		execl( "/bin/sh", "sh", stub, (char*)NULL );
	}

	// log into the data dir, else /tmp. WEBOS_LOG_APPEND: restarted by sdlmgr.cpp's wl_mali fallback, keep the log.
	char logPath[PATH_MAX];
	const char *logMode = getenv( "WEBOS_LOG_APPEND" ) ? "a" : "w";
	snprintf( logPath, sizeof(logPath), "%s/portal-webos.log", bHaveData ? s_dataDir : "/tmp" );
	if ( !freopen( logPath, logMode, stdout ) )
		freopen( "/tmp/portal-webos.log", logMode, stdout );
	dup2( fileno(stdout), fileno(stderr) );
	setvbuf( stdout, NULL, _IOLBF, 0 );
	setvbuf( stderr, NULL, _IONBF, 0 );

	printf( "webOS launcher: app dir '%s', data dir '%s' (%s)\n", s_appDir, s_dataDir, bHaveData ? "found" : "NOT FOUND" );
	for ( int i = 0; i < argc; i++ ) printf( "  argv[%d] = %s\n", i, argv[i] );

	if ( !bHaveData )
	{
		printf( "No game data found. Copy the hl2, portal and platform folders into a 'portal-webos' folder on a USB drive.\n"
			"Searched: $PORTAL_DATA ('%s'),", getenv( "PORTAL_DATA" ) ? getenv( "PORTAL_DATA" ) : "" );
		for ( int i = 0; s_pszDataPatterns[i]; i++ )
			printf( " %s", s_pszDataPatterns[i] );
		printf( " %s (each must contain portal/gameinfo.txt)\n", s_dataDir );
		WebOS_Toast( "Portal: game data not found. Copy the hl2, portal and platform folders into a folder named portal-webos on a USB drive." );
		exit( 1 );
	}

	static char binDir[PATH_MAX], ldPath[PATH_MAX*3];
	snprintf( binDir, sizeof(binDir), "%s/bin", s_appDir );
	const char *oldLd = getenv( "LD_LIBRARY_PATH" );
	snprintf( ldPath, sizeof(ldPath), "%s/lib:%s/bin%s%s", s_appDir, s_appDir, oldLd ? ":" : "", oldLd ? oldLd : "" );
	setenv( "LD_LIBRARY_PATH", ldPath, 1 );
	setenv( "APP_LIB_PATH", binDir, 1 );
	setenv( "VALVE_GAME_PATH", s_dataDir, 1 );
	if ( !getenv( "XDG_RUNTIME_DIR" ) ) setenv( "XDG_RUNTIME_DIR", "/tmp/xdg", 1 );
	setenv( "SDL_WEBOS_ACCESS_POLICY_KEYS_BACK", "true", 0 );
	// answer the app manager's relaunch event (icon tapped while running): SDL raises the window
	setenv( "SDL_WEBOS_REGISTER_APP", "true", 0 );
	chdir( s_dataDir );

	// argv: binary, then cmdline.txt (data dir overrides app dir), dropping the JSON blob webOS passes
	int n_args = 0;
	s_argv[n_args++] = argv[0];
	char cmdPath[PATH_MAX];
	snprintf( cmdPath, sizeof(cmdPath), "%s/cmdline.txt", s_dataDir );
	FILE *f = fopen( cmdPath, "r" );
	if ( !f ) { snprintf( cmdPath, sizeof(cmdPath), "%s/cmdline.txt", s_appDir ); f = fopen( cmdPath, "r" ); }
	if ( f )
	{
		size_t len = fread( s_cmdline, 1, sizeof(s_cmdline) - 1, f );
		s_cmdline[len] = 0;
		fclose( f );
	}
	else
		strcpy( s_cmdline, "-game portal -fullscreen -w 1280 -h 720 -nosteam -insecure -nouserclip +cl_showfps 1" );

	for ( char *tok = strtok( s_cmdline, " \t\r\n" ); tok && n_args < 250; tok = strtok( NULL, " \t\r\n" ) )
		s_argv[n_args++] = tok;
	s_argv[n_args++] = (char*)"-basedir";
	s_argv[n_args++] = s_dataDir;
	for ( int i = 1; i < argc && n_args < 255; i++ )
		if ( argv[i][0] != '{' ) s_argv[n_args++] = argv[i];
	s_argv[n_args] = NULL;
	argc = n_args;
	argv = s_argv;
}
#endif // PLATFORM_WEBOS

int main( int argc, char *argv[] )
{
#ifdef PLATFORM_WEBOS
	if( WebOS_EnvOn("WEBOS_WLMALI") && getenv("NO_EXECVE_AGAIN") == NULL )
	{
		// Started with the optional libmali bundle: set up in place, without the re-exec. The start script's
		// LD_LIBRARY_PATH has the bundle's lib/ ahead of the app's lib/ and bin/; WebOS_Setup's would put the app's first.
		WebOS_Setup( argc, argv );
		setenv( "NO_EXECVE_AGAIN", "1", 1 );
	}
	{
		struct sigaction sa = {};
		sa.sa_sigaction = WebOS_CrashHandler;
		sa.sa_flags = SA_SIGINFO;
		const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE };
		for ( int i = 0; i < 4; i++ )
			sigaction( sigs[i], &sa, NULL );
	}
	if( getenv("NO_EXECVE_AGAIN") == NULL )
	{
		WebOS_Setup( argc, argv );
		extern char** environ;
		setenv("NO_EXECVE_AGAIN", "1", 1);
		execve( "/proc/self/exe", argv, environ );
		perror( "execve" );
	}
	else
	{
		// re-exec'd: stdout/stderr already point at the log (inherited fds)
		setvbuf( stdout, NULL, _IOLBF, 0 );
		setvbuf( stderr, NULL, _IONBF, 0 );
	}
#endif
	char ld_path[4196];
	char *path = "bin/";
	char *ld_env;

	if( (ld_env = getenv("LD_LIBRARY_PATH")) != NULL )
	{
		snprintf(ld_path, sizeof(ld_path), "%s:bin/", ld_env);
		path = ld_path;
	}

	setenv("LD_LIBRARY_PATH", path, 1);

	extern char** environ;
	if( getenv("NO_EXECVE_AGAIN") == NULL )
	{
		setenv("NO_EXECVE_AGAIN", "1", 1);
		execve(argv[0], argv, environ);
	}

	void *launcher = NULL;
#ifdef PLATFORM_WEBOS
	if( getenv("APP_LIB_PATH") )	// set by WebOS_Setup: the binaries live apart from the cwd (data dir)
	{
		char launcherPath[PATH_MAX];
		snprintf( launcherPath, sizeof(launcherPath), "%s/liblauncher" DLL_EXT_STRING, getenv("APP_LIB_PATH") );
		launcher = dlopen( launcherPath, RTLD_NOW );
	}
	if ( !launcher )
#endif
		launcher = dlopen( "bin/liblauncher" DLL_EXT_STRING, RTLD_NOW );
	if ( !launcher )
		fprintf( stderr, "%s\nFailed to load the launcher\n", dlerror() );

	if( !launcher )
		launcher = dlopen( "bin/launcher" DLL_EXT_STRING, RTLD_NOW );

	if ( !launcher )
	{
		fprintf( stderr, "%s\nFailed to load the launcher\n", dlerror() );
		return 0;
	}

	LauncherMain_t main = (LauncherMain_t)dlsym( launcher, "LauncherMain" );
	if ( !main )
	{
		fprintf( stderr, "Failed to load the launcher entry proc\n" );
		return 0;
	}

#if defined(__clang__) && !defined(OSX) && !defined(PLATFORM_WEBOS)
	// When building with clang we absolutely need the allocator to always
	// give us 16-byte aligned memory because if any objects are tagged as
	// being 16-byte aligned then clang will generate SSE instructions to move
	// and initialize them, and an allocator that does not respect the
	// contract will lead to crashes. On Linux we normally use the default
	// allocator which does not give us this alignment guarantee.
	// The google tcmalloc allocator gives us this guarantee.
	// Test the current allocator to make sure it gives us the required alignment.
	void* pointers[20];
	for (int i = 0; i < ARRAYSIZE(pointers); ++i)
	{
		void* p = malloc( 16 );
		pointers[ i ] = p;
		if ( ( (size_t)p ) & 0xF )
		{
			printf( "%p is not 16-byte aligned. Aborting.\n", p );
			printf( "Pass /define:CLANG to VPC to correct this.\n" );
			return -10;
		}
	}
	for (int i = 0; i < ARRAYSIZE(pointers); ++i)
	{
		if ( pointers[ i ] )
			free( pointers[ i ] );
	}

	if ( __has_feature(address_sanitizer) )
	{
		printf( "Address sanitizer is enabled.\n" );
	}
	else
	{
		printf( "No address sanitizer!\n" );
	}
#endif

	WaitForDebuggerConnect( argc, argv, 30 );

	return main( argc, argv );
}

#else
#error
#endif // WIN32 || POSIX


#else // X360
//-----------------------------------------------------------------------------
// 360 Quick and dirty command line parsing. Returns true if key found,
// false otherwise. Caller can optionally get next argument.
//-----------------------------------------------------------------------------
bool ParseCommandLineArg( const char *pCmdLine, const char* pKey, char* pValueBuff = NULL, int valueBuffSize = 0 )
{
	int keyLen = (int)strlen( pKey );
	const char* pArg = pCmdLine;
	for ( ;; )
	{
		// scan for match
		pArg = strstr( (char*)pArg, pKey );
		if ( !pArg )
		{
			return false;
		}
		
		// found, but could be a substring
		if ( pArg[keyLen] == '\0' || pArg[keyLen] == ' ' )
		{
			// exact match
			break;
		}

		pArg += keyLen;
	}

	if ( pValueBuff )
	{
		// caller wants next token
		// skip past key and whitespace
		pArg += keyLen;
		while ( *pArg == ' ' )
		{
			pArg++;
		}

		int i;
		for ( i=0; i<valueBuffSize; i++ )
		{
			pValueBuff[i] = *pArg;
			if ( *pArg == '\0' || *pArg == ' ' )
				break;
			pArg++;
		}
		pValueBuff[i] = '\0';
	}
	
	return true;
}

//-----------------------------------------------------------------------------
// 360 Quick and dirty command line arg stripping.
//-----------------------------------------------------------------------------
void StripCommandLineArg( const char *pCmdLine, char *pNewCmdLine, const char *pStripArg )
{
	// cannot operate in place
	assert( pCmdLine != pNewCmdLine );

	int numTotal = strlen( pCmdLine ) + 1;
	const char* pArg = strstr( pCmdLine, pStripArg );
	if ( !pArg )
	{
		strcpy( pNewCmdLine, pCmdLine );
		return;
	}

	int numDiscard = strlen( pStripArg );
	while ( pArg[numDiscard] && ( pArg[numDiscard] != '-' && pArg[numDiscard] != '+' ) )
	{
		// eat whitespace up to the next argument
		numDiscard++;
	}

	memcpy( pNewCmdLine, pCmdLine, pArg - pCmdLine );
	memcpy( pNewCmdLine + ( pArg - pCmdLine ), (void*)&pArg[numDiscard], numTotal - ( pArg + numDiscard - pCmdLine  ) );

	// ensure we don't leave any trailing whitespace, occurs if last arg is stripped
	int len = strlen( pNewCmdLine );
	while ( len > 0 &&  pNewCmdLine[len-1] == ' ' )
	{
		len--;
	}
	pNewCmdLine[len] = '\0';
}

//-----------------------------------------------------------------------------
// 360 Conditional spew
//-----------------------------------------------------------------------------
void Spew( const char *pFormat, ... )
{
#if defined( _DEBUG )
	char	msg[2048];
	va_list	argptr;

	va_start( argptr, pFormat );
	vsprintf( msg, pFormat, argptr );
	va_end( argptr );

	OutputDebugString( msg );
#endif
}

//-----------------------------------------------------------------------------
// Adheres to possible xbox exclude paths in for -dvddev mode.
//-----------------------------------------------------------------------------
bool IsBinExcluded( const char *pRemotePath, bool *pExcludeAll )
{
	*pExcludeAll = false;
	bool bIsBinExcluded = false;

	// find optional exclusion file
	char szExcludeFile[MAX_PATH];
	sprintf( szExcludeFile, "%s\\xbox_exclude_paths.txt", pRemotePath );
	HANDLE hFile = CreateFile( szExcludeFile, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL );
	if ( hFile != INVALID_HANDLE_VALUE )
	{
		int len = GetFileSize( hFile, NULL );
		if ( len > 0 )
		{
			char *pBuffer = ( char *)malloc( len + 1 );
			memset( pBuffer, 0, len+1 );
			DWORD numBytesRead;
			if ( ReadFile( hFile, pBuffer, len, &numBytesRead, NULL ) )
			{
				strlwr( pBuffer );
				if ( strstr( pBuffer, "\"*\"" ) )
				{
					*pExcludeAll = true;
					bIsBinExcluded = true;
				}
				else if ( strstr( pBuffer, "\"\\bin\"" ) )
				{
					// override file either specifies an exclusion of the root or the bin directory
					bIsBinExcluded = true;
				}
			}
			free( pBuffer );
		}
		CloseHandle( hFile );
	}

	return bIsBinExcluded;
}

//-----------------------------------------------------------------------------
// Get the new entry point and command line
//-----------------------------------------------------------------------------
LauncherMain_t GetLaunchEntryPoint( char *pNewCommandLine )
{
	HMODULE		hModule;
	char		*pCmdLine;

	// determine source of our invocation, internal or external
	// a valid launch payload will have an embedded command line
	// command line could be from internal restart in dev or retail mode
	CXboxLaunch xboxLaunch;
	int payloadSize;
	unsigned int launchID;
	char *pPayload;
	bool bInternalRestart = xboxLaunch.GetLaunchData( &launchID, (void**)&pPayload, &payloadSize );
	if ( !bInternalRestart || !payloadSize || launchID != VALVE_LAUNCH_ID )
	{
		// launch is not ours
		if ( launchID == LAUNCH_DATA_DEMO_ID )
		{
			// data is a demo blob, not ready to handle yet, so ignore
		}

		// could be first time, get command line from system
		pCmdLine = GetCommandLine();
		if ( !stricmp( pCmdLine, "\"default.xex\"" ) )
		{
			// matches retail xex and no arguments, mut be first time retail launch
			pCmdLine = "default.xex -dvd";
#if defined( _MEMTEST )
			pCmdLine = "default.xex -dvd +mat_picmip 2";
#endif
		}
	}
	else
	{
		// get embedded command line from payload
		pCmdLine = pPayload;
	}

	int launchFlags = xboxLaunch.GetLaunchFlags();
#if !defined( _CERT )
	if ( launchFlags & LF_ISDEBUGGING )
	{
		while ( !DmIsDebuggerPresent() )
		{
		}

		Sleep( 1000 );
		Spew( "Resuming debug session.\n" );
	}
#endif

	if ( launchID == VALVE_LAUNCH_ID )
	{
		// unforunately, the xbox erases its internal store upon first fetch
		// must re-establish it so the payload that contains other data (past command line) can be accessed by the game
		// the launch data will be owned by tier0 and supplied to game
		xboxLaunch.SetLaunchData( pPayload, payloadSize, launchFlags );
	}

	// The 360 has no paths and therefore the xex must reside in the same location as the dlls.
	// Only the xex must reside locally, on the box, but the dlls can be mounted from the remote share.
	// Resolve all known implicitly loaded dlls to be explicitly loaded now to allow their remote location.
	const char *pImplicitDLLs[] =
	{
		"tier0_360.dll",
		"vstdlib_360.dll",
		"vxbdm_360.dll",

		// last slot reserved, as dynamic, used to determine which application gets launched
		"???"
	};

	// Corresponds to pImplicitDLLs. A dll load failure is only an error if that dll is tagged as required.
	const bool bDllRequired[] = 
	{
		true,	// tier0
		true,	// vstdlib
		false,	// vxbdm
		true,	// ???
	};

	char gameName[32];
	bool bDoChooser = false;
	if ( !ParseCommandLineArg( pCmdLine, "-game", gameName, sizeof( gameName ) ) )
	{
		// usage of remote share requires a game (default to hl2) 
		// remote share mandates an absolute game path which is detected by the host
		strcpy( gameName, "hl2" );
		bDoChooser = true;
	}
	else
	{
		// sanitize a possible absolute game path back to expected game name
		char *pSlash = strrchr( gameName, '\\' );
		if ( pSlash )
		{
			memcpy( gameName, pSlash+1, strlen( pSlash+1 )+1 );
		}
	}

	char shareName[32];
	if ( !ParseCommandLineArg( pCmdLine, "-share", shareName, sizeof( shareName ) ) )
	{
		// usage of remote share requires a share name for the game folder (default to game) 
		strcpy( shareName, "game" );
	}

	if ( ( xboxLaunch.GetLaunchFlags() & LF_EXITFROMGAME ) && !( xboxLaunch.GetLaunchFlags() & LF_GAMERESTART ) )
	{
		// exiting from a game back to chooser
		bDoChooser = true;
	}

	// If we're restarting from an invite, we're funneling into TF2
	if ( launchFlags & LF_INVITERESTART )
	{
		strcpy( gameName, "tf" );
		bDoChooser = false;
	}

	// resolve which application gets launched
	if ( bDoChooser )
	{
		// goto high level 1 of N game selector
		pImplicitDLLs[ARRAYSIZE( pImplicitDLLs )-1] = "AppChooser_360.dll"; 
	}
	else
	{
		pImplicitDLLs[ARRAYSIZE( pImplicitDLLs )-1] = "launcher_360.dll";
	}

	// the base path is the where the game is predominantly anchored
	char basePath[128];
	// a remote path is for development mode only, on the host pc
	char remotePath[128];

#if !defined( _CERT )
	if ( !ParseCommandLineArg( pCmdLine, "-dvd" ) )
	{
		// development mode only, using host pc
		// auto host name detection can be overriden via command line
		char hostName[32];
		if ( !ParseCommandLineArg( pCmdLine, "-host", hostName, sizeof( hostName ) ) )
		{
			// auto detect, the 360 machine name must be <HostPC>_360
			DWORD length = sizeof( hostName );
			HRESULT hr = DmGetXboxName( hostName, &length );
			if ( hr != XBDM_NOERR )
			{
				Spew( "FATAL: Could not get xbox name: %s\n", hostName );
				return NULL;
			}
			char *p = strstr( hostName, "_360" );
			if ( !p )
			{
				Spew( "FATAL: Xbox name must be <HostPC>_360\n" );
				return NULL;
			}
			*p = '\0';
		}

		sprintf( remotePath, "net:\\smb\\%s\\%s", hostName, shareName );

		// network remote shares seem to be buggy, but always manifest as the gamedir being unaccessible
		// validate now, otherwise longer wait until process eventually fails
		char szFullPath[MAX_PATH];
		WIN32_FIND_DATA findData;
		sprintf( szFullPath, "%s\\%s\\*.*", remotePath, gameName );
		HANDLE hFindFile = FindFirstFile( szFullPath, &findData );
		if ( hFindFile == INVALID_HANDLE_VALUE )
		{
			Spew( "*******************************************************************\n" );
			Spew( "FATAL: Access to remote share '%s' on host PC lost. Forcing cold reboot.\n", szFullPath );
			Spew( "FATAL: After reboot completes to dashboard, restart application.\n" );
			Spew( "*******************************************************************\n" );
			DmRebootEx( DMBOOT_COLD, NULL, NULL, NULL );
			return NULL;
		}
		FindClose( hFindFile );
	}
#endif

	char *searchPaths[2];
	searchPaths[0] = basePath;
	int numSearchPaths = 1;

	bool bExcludeAll = false;
	bool bAddRemotePath = false;

	if ( ParseCommandLineArg( pCmdLine, "-dvd" ) )
	{
		// game runs from dvd only 
		strcpy( basePath, "d:" );
	}
	else if ( ParseCommandLineArg( pCmdLine, "-dvddev" ) )
	{
		// dvd development, game runs from dvd and can fall through to access remote path
		// check user configuration for possible \bin exclusion from Xbox HDD
		strcpy( basePath, "d:" );
		
		if ( IsBinExcluded( remotePath, &bExcludeAll ) )
		{
			searchPaths[0] = remotePath;
			numSearchPaths = 1;
		}
		else
		{
			searchPaths[0] = basePath;
			searchPaths[1] = remotePath;
			numSearchPaths = 2;
		}

		if ( bExcludeAll )
		{
			// override, user has excluded everything, game runs from remote path only
			strcpy( basePath, remotePath );
		}
		else
		{
			// -dvddev appends a -remote <remotepath> for the filesystem to detect
			bAddRemotePath = true;
		}
	}
	else
	{
		// game runs from remote path only
		strcpy( basePath, remotePath );
	}

	// load all the dlls specified
	char dllPath[MAX_PATH];
	for ( int i=0; i<ARRAYSIZE( pImplicitDLLs ); i++ )
	{
		hModule = NULL;
		for ( int j = 0; j < numSearchPaths; j++ )
		{
			sprintf( dllPath, "%s\\bin\\%s", searchPaths[j], pImplicitDLLs[i] );
			hModule = LoadLibrary( dllPath );
			if ( hModule )
			{
				break;
			}
		}
		if ( !hModule && bDllRequired[i] )
		{
			Spew( "FATAL: Failed to load dll: '%s'\n", dllPath );
			return NULL;
		}
	}

	char cleanCommandLine[512];
	char tempCommandLine[512];
	StripCommandLineArg( pCmdLine, tempCommandLine, "-basedir" );
	StripCommandLineArg( tempCommandLine, cleanCommandLine, "-game" );

	if ( bAddRemotePath )
	{
		// the remote path is only added for -dvddev mode
		StripCommandLineArg( cleanCommandLine, tempCommandLine, "-remote" );
		sprintf( cleanCommandLine, "%s -remote %s", tempCommandLine, remotePath );
	}

	// set the alternate command line
	sprintf( pNewCommandLine, "%s -basedir %s -game %s\\%s", cleanCommandLine, basePath, basePath, gameName );

	// the 'main' export is guaranteed to be at ordinal 1
	// the library is already loaded, this just causes a lookup that will resolve against the shortname
	const char *pLaunchDllName = pImplicitDLLs[ARRAYSIZE( pImplicitDLLs )-1];
	hModule = LoadLibrary( pLaunchDllName );
	LauncherMain_t main = (LauncherMain_t)GetProcAddress( hModule, (LPSTR)1 );
	if ( !main )
	{
		Spew( "FATAL: 'LauncherMain' entry point not found in %s\n", pLaunchDllName );
		return NULL;
	}

	return main;
}

//-----------------------------------------------------------------------------
// 360 Application Entry Point.
//-----------------------------------------------------------------------------
VOID __cdecl main()
{
	char newCmdLine[512];
	LauncherMain_t newMain = GetLaunchEntryPoint( newCmdLine );
	if ( newMain )
	{
		// 360 has no concept of instances, spoof one 
		newMain( (HINSTANCE)1, (HINSTANCE)0, (LPSTR)newCmdLine, 0 );
	}
}
#endif
