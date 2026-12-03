//========================================================================================
// webOS: GL command thread.
//
// On the LG TVs more than half of the engine's render thread is spent inside the Mali
// driver. This file moves the driver work to its own thread: every entry of the GL function
// table (gGL) is replaced by a stub that records the call in a ring buffer, and a dedicated
// thread that owns the GL context replays the calls.
//
//  - calls that return nothing and take only values are recorded (the hot ones listed below)
//  - calls that take a pointer to data are recorded together with a copy of the data
//  - draws from client-memory vertex/index buffers (the dynamic "pseudo" buffers) are
//    recorded together with a copy of the vertices and indices they use
//  - everything else waits for the queue to drain and runs synchronously on the GL thread
//
// WEBOS_GL_THREAD=0 in the environment turns it off.
//========================================================================================
#include "togles/rendermechanism.h"
#include "tier0/dbg.h"
#include "tier0/platform.h"

#ifdef PLATFORM_WEBOS

#include <pthread.h>
#include <semaphore.h>
#include <sched.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <atomic>
#include <new>

#include "glthread.h"
int g_nGLTTestFlags = 0;	// diagnostic, second number in /tmp/glt_test: 1 = skip copies between render targets

namespace
{

enum
{
	RING_BITS = 24,
	RING_SIZE = 1 << RING_BITS,
	RING_MASK = RING_SIZE - 1,
	MAX_CMD_PAYLOAD = 1 << 20,			// larger payloads take the synchronous path
	MAX_COPY_BUFFER = 256 * 1024,
	IDLE_SPINS = 60000,					// about half a millisecond before the GL thread goes to sleep
	SYNC_SPINS = 20000,
	MAX_ATTRIBS = 16
};

struct CmdHdr
{
	void ( *exec )( void *pPayload );	// NULL: padding up to the end of the ring
	uint32_t size;						// header + payload, multiple of CMD_ALIGN
};
// every command is a multiple of the header size (8 bytes on 32-bit, 16 on 64-bit), so the gap before the ring end
// always has room for a padding header
const uint32_t CMD_ALIGN = sizeof( CmdHdr ) > 8 ? (uint32_t)sizeof( CmdHdr ) : 8u;

char *s_pRing = NULL;
std::atomic<uint32_t> s_nWrite( 0 );		// published by the producer
std::atomic<uint32_t> s_nRead( 0 );		// published by the GL thread
uint32_t s_nWriteLocal = 0;
uint32_t s_nPendingSize = 0;
std::atomic<int> s_nSleeping( 0 );
std::atomic_flag s_ProducerLock = ATOMIC_FLAG_INIT;
sem_t s_semWake;
sem_t s_semStarted;
pthread_t s_Thread;
__thread int t_bGLThread = 0;
bool s_bActive = false;
void ( *s_pfnThreadInit )( void * ) = NULL;
void *s_pThreadInitArg = NULL;

// statistics
uint32_t s_nStatCmds = 0, s_nStatSync = 0, s_nStatClientDraws = 0, s_nStatSleeps = 0, s_nStatFull = 0;
double s_flStatSleepTime = 0;
double s_flStatCopyBytes = 0;
struct SyncName_t { const char *pName; int nCount; };
SyncName_t s_SyncNames[48];
int s_nSyncNames = 0;

inline void ProducerLock()
{
	while ( s_ProducerLock.test_and_set( std::memory_order_acquire ) )
		sched_yield();
}

inline void ProducerUnlock()
{
	s_ProducerLock.clear( std::memory_order_release );
}

inline void WaitForSpace( uint32_t nNewWrite )
{
	// the ring may never hold more than RING_SIZE unread bytes
	int nSpins = 0;
	while ( (uint32_t)( nNewWrite - s_nRead.load( std::memory_order_acquire ) ) > (uint32_t)RING_SIZE )
	{
		if ( s_nSleeping.load() && s_nSleeping.exchange( 0 ) )
			sem_post( &s_semWake );
		if ( nSpins == 0 )
			s_nStatFull++;
		if ( ++nSpins > 100 )
			usleep( 100 );
		else
			sched_yield();
	}
}

// Reserves a command; returns its payload. Must be followed by EndCmd().
inline void *BeginCmd( void ( *exec )( void * ), uint32_t nPayload )
{
	ProducerLock();
	uint32_t nTotal = ( (uint32_t)sizeof( CmdHdr ) + nPayload + CMD_ALIGN - 1 ) & ~( CMD_ALIGN - 1 );
	Assert( nTotal <= (uint32_t)RING_SIZE );	// larger commands would wait for space forever
	uint32_t w = s_nWriteLocal;
	uint32_t nPhys = w & RING_MASK;
	if ( nPhys + nTotal > (uint32_t)RING_SIZE )
	{
		uint32_t nPad = RING_SIZE - nPhys;
		WaitForSpace( w + nPad );
		CmdHdr *pPad = (CmdHdr *)( s_pRing + nPhys );
		pPad->exec = NULL;
		pPad->size = nPad;
		w += nPad;
		s_nWriteLocal = w;
		s_nWrite.store( w, std::memory_order_release );
		nPhys = 0;
	}
	WaitForSpace( w + nTotal );
	CmdHdr *pHdr = (CmdHdr *)( s_pRing + nPhys );
	pHdr->exec = exec;
	pHdr->size = nTotal;
	s_nPendingSize = nTotal;
	return pHdr + 1;
}

inline void EndCmd()
{
	s_nWriteLocal += s_nPendingSize;
	s_nStatCmds++;
	s_nWrite.store( s_nWriteLocal );	// seq_cst: pairs with the sleep check of the GL thread
	if ( s_nSleeping.load() && s_nSleeping.exchange( 0 ) )
		sem_post( &s_semWake );
	ProducerUnlock();
}

template< typename L > void ExecClosure( void *p )
{
	( *(L *)p )();
}

// Records a closure whose captures are plain values.
template< typename L > inline void PushAsync( const L &l )
{
	void *p = BeginCmd( &ExecClosure< L >, sizeof( L ) );
	memcpy( p, &l, sizeof( L ) );
	EndCmd();
}

struct SyncCmd_t
{
	void ( *thunk )( void * );
	void *pCtx;
	std::atomic<int> *pDone;
};

void ExecSync( void *p )
{
	SyncCmd_t *c = (SyncCmd_t *)p;
	c->thunk( c->pCtx );
	c->pDone->store( 1 );
}

// call histogram for tuning
bool s_bCount = false;
struct CmdCount_t { const char *pName; uint32_t nCount; };
CmdCount_t s_CmdCounts[96];
int s_nCmdCounts = 0;
uint32_t s_nUniformVec4 = 0, s_nUniformMaxCount = 0;
void CountCmdSlow( const char *pName )
{
	for ( int i = 0; i < s_nCmdCounts; i++ )
	{
		if ( s_CmdCounts[i].pName == pName )
		{
			s_CmdCounts[i].nCount++;
			return;
		}
	}
	if ( s_nCmdCounts < 96 )
	{
		s_CmdCounts[s_nCmdCounts].pName = pName;
		s_CmdCounts[s_nCmdCounts].nCount = 1;
		s_nCmdCounts++;
	}
}
inline void CountCmd( const char *pName )
{
	if ( s_bCount )
		CountCmdSlow( pName );
}

void NoteSync( const char *pName )
{
	s_nStatSync++;
	for ( int i = 0; i < s_nSyncNames; i++ )
	{
		if ( s_SyncNames[i].pName == pName )
		{
			s_SyncNames[i].nCount++;
			return;
		}
	}
	if ( s_nSyncNames < (int)( sizeof( s_SyncNames ) / sizeof( s_SyncNames[0] ) ) )
	{
		s_SyncNames[s_nSyncNames].pName = pName;
		s_SyncNames[s_nSyncNames].nCount = 1;
		s_nSyncNames++;
	}
}

void RunSyncRaw( void ( *thunk )( void * ), void *pCtx, const char *pName )
{
	std::atomic<int> done( 0 );
	SyncCmd_t *c = (SyncCmd_t *)BeginCmd( &ExecSync, sizeof( SyncCmd_t ) );
	c->thunk = thunk;
	c->pCtx = pCtx;
	c->pDone = &done;
	NoteSync( pName );
	EndCmd();
	int nSpins = 0;
	while ( !done.load( std::memory_order_acquire ) )
	{
		if ( ++nSpins > SYNC_SPINS )
			usleep( 100 );
	}
}

// Runs a closure on the GL thread and waits for it.
template< typename L > inline void RunSync( L &l, const char *pName )
{
	RunSyncRaw( &ExecClosure< L >, &l, pName );
}

//----------------------------------------------------------------------------------------
// One stub set per GL function, generated from the function list.
//----------------------------------------------------------------------------------------
#define GL_EXT( x, glmajor, glminor )
#define GL_FUNC( ext, req, ret, fn, arg, call ) \
	ret ( *real_##fn ) arg = NULL; \
	ret sync_##fn arg \
	{ \
		if ( t_bGLThread ) \
			return real_##fn call; \
		ret r; \
		auto l = [&] { r = real_##fn call; }; \
		RunSync( l, #fn ); \
		return r; \
	}
#define GL_FUNC_VOID( ext, req, fn, arg, call ) \
	void ( *real_##fn ) arg = NULL; \
	void sync_##fn arg \
	{ \
		if ( t_bGLThread ) \
		{ \
			real_##fn call; \
			return; \
		} \
		auto l = [&] { real_##fn call; }; \
		RunSync( l, #fn ); \
	} \
	inline void async_##fn arg \
	{ \
		if ( t_bGLThread ) \
		{ \
			real_##fn call; \
			return; \
		} \
		CountCmd( #fn ); \
		auto l = [=] { real_##fn call; }; \
		PushAsync( l ); \
	}
#include "togles/glfuncs.inl"
#undef GL_FUNC_VOID
#undef GL_FUNC
#undef GL_EXT

//----------------------------------------------------------------------------------------
// Producer-side shadow of the state needed to recognise client-memory arrays.
//----------------------------------------------------------------------------------------
struct ShadowAttrib_t
{
	bool bEnabled;
	bool bClient;
	GLint size;
	GLenum type;
	GLboolean normalized;
	GLsizei stride;
	const void *pPtr;
};

GLuint s_nArrayBuf = 0, s_nElemBuf = 0;
ShadowAttrib_t s_Attribs[MAX_ATTRIBS];

void custom_glBindBuffer( GLenum target, GLuint buffer )
{
	if ( t_bGLThread )
	{
		real_glBindBuffer( target, buffer );
		return;
	}
	CountCmd( "glBindBuffer" );
	if ( target == GL_ARRAY_BUFFER )
		s_nArrayBuf = buffer;
	else if ( target == GL_ELEMENT_ARRAY_BUFFER )
		s_nElemBuf = buffer;
	auto l = [=] { real_glBindBuffer( target, buffer ); };
	PushAsync( l );
}

void custom_glEnableVertexAttribArray( GLuint index )
{
	if ( !t_bGLThread && index < MAX_ATTRIBS )
		s_Attribs[index].bEnabled = true;
	async_glEnableVertexAttribArray( index );
}

void custom_glDisableVertexAttribArray( GLuint index )
{
	if ( !t_bGLThread && index < MAX_ATTRIBS )
		s_Attribs[index].bEnabled = false;
	async_glDisableVertexAttribArray( index );
}

void custom_glVertexAttribPointer( GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const GLvoid *pPtr )
{
	if ( t_bGLThread )
	{
		real_glVertexAttribPointer( index, size, type, normalized, stride, pPtr );
		return;
	}
	CountCmd( "glVertexAttribPointer" );
	if ( index < MAX_ATTRIBS )
	{
		ShadowAttrib_t &a = s_Attribs[index];
		a.bClient = ( s_nArrayBuf == 0 );
		a.size = size;
		a.type = type;
		a.normalized = normalized;
		a.stride = stride;
		a.pPtr = pPtr;
		if ( a.bClient )
			return;		// sent with each draw, together with a copy of the vertices
	}
	auto l = [=] { real_glVertexAttribPointer( index, size, type, normalized, stride, pPtr ); };
	PushAsync( l );
}

inline uint32_t TypeBytes( GLenum type )
{
	switch ( type )
	{
	case GL_BYTE:
	case GL_UNSIGNED_BYTE:
		return 1;
	case GL_SHORT:
	case GL_UNSIGNED_SHORT:
	case 0x140B: // GL_HALF_FLOAT
		return 2;
	default:
		return 4;
	}
}

struct DrawAttrib_t
{
	GLuint index;
	GLint size;
	GLenum type;
	GLboolean normalized;
	GLsizei stride;
	const void *pPtr;
};

struct DrawCmd_t
{
	uint8_t bArrays, bBaseVertex, nAttribs, pad;
	GLenum mode;
	GLuint start, end;
	GLsizei count;
	GLenum type;
	const void *pIndices;
	GLint nBase;
	GLuint nRestoreArrayBuf;
	DrawAttrib_t a[MAX_ATTRIBS];
};

// diagnostic: /tmp/glt_test holding 1 = every draw scissored to one pixel (no fragment work), 2 = draws skipped
int s_nTest = 0;
struct TestScissor_t
{
	GLint box[4];
	GLboolean bOn;
	TestScissor_t()
	{
		bOn = real_glIsEnabled( GL_SCISSOR_TEST );
		real_glGetIntegerv( GL_SCISSOR_BOX, box );
		real_glEnable( GL_SCISSOR_TEST );
		if ( s_nTest >= 10 ) real_glScissor( 0, 0, 1280 * s_nTest / 100, 720 ); else real_glScissor( 0, 0, 1, 1 );
	}
	~TestScissor_t()
	{
		real_glScissor( box[0], box[1], box[2], box[3] );
		if ( !bOn )
			real_glDisable( GL_SCISSOR_TEST );
	}
};
// diagnostic draw filters (flags in /tmp/glt_test): 64 skip stencil-tested draws, 128 skip blended draws,
// 256 skip draws without stencil test, 512 skip draws that do not write depth, 1024 skip draws that write depth and do not blend
bool s_bInClientDraw = false;	// diagnostic: 65536 skips draws that read client memory, 131072 skips the others
inline bool TestSkip()
{
	const int f = g_nGLTTestFlags;
	if ( ( f & 65536 ) && s_bInClientDraw ) return true;
	if ( ( f & 131072 ) && !s_bInClientDraw ) return true;
	if ( !( f & 0x7C0 ) )
		return false;
	const bool bStencil = real_glIsEnabled( GL_STENCIL_TEST ) != 0;
	const bool bBlend = real_glIsEnabled( GL_BLEND ) != 0;
	GLboolean bDepthMask = 1;
	real_glGetBooleanv( GL_DEPTH_WRITEMASK, &bDepthMask );
	if ( ( f & 64 ) && bStencil ) return true;
	if ( ( f & 128 ) && bBlend ) return true;
	if ( ( f & 256 ) && !bStencil ) return true;
	if ( ( f & 512 ) && !bDepthMask ) return true;
	if ( ( f & 1024 ) && bDepthMask && !bBlend ) return true;
	return false;
}
#define GLT_TEST_DRAW( call ) 	do { if ( TestSkip() ) break; 		if ( s_nTest == 1 || s_nTest >= 10 ) { TestScissor_t _ts; call; } else if ( s_nTest != 2 ) { call; } 	} while ( 0 )
void DrawElemBV( GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const GLvoid *pIndices, GLint nBase )
{
	GLT_TEST_DRAW( real_glDrawRangeElementsBaseVertex( mode, start, end, count, type, pIndices, nBase ) );
}
void DrawElem( GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const GLvoid *pIndices )
{
	GLT_TEST_DRAW( real_glDrawRangeElements( mode, start, end, count, type, pIndices ) );
}
void DrawArr( GLenum mode, GLint first, GLsizei count )
{
	GLT_TEST_DRAW( real_glDrawArrays( mode, first, count ) );
}

double s_flSpanClient = 0, s_flCountClient = 0, s_flSpanBuf = 0, s_flCountBuf = 0, s_flSpanHint = 0;
uint32_t s_nSpanMax = 0;

void ExecDraw( void *p )
{
	DrawCmd_t *c = (DrawCmd_t *)p;
	s_bInClientDraw = true;
	if ( ( g_nGLTTestFlags & 65536 ) )
	{
		s_bInClientDraw = false;
		return;
	}
	if ( c->nAttribs )
	{
		real_glBindBuffer( GL_ARRAY_BUFFER, 0 );
		for ( int i = 0; i < c->nAttribs; i++ )
			real_glVertexAttribPointer( c->a[i].index, c->a[i].size, c->a[i].type, c->a[i].normalized, c->a[i].stride, c->a[i].pPtr );
	}
	if ( c->bArrays )
		DrawArr( c->mode, (GLint)c->start, c->count );
	else if ( c->bBaseVertex )
		DrawElemBV( c->mode, c->start, c->end, c->count, c->type, c->pIndices, c->nBase );
	else
		DrawElem( c->mode, c->start, c->end, c->count, c->type, c->pIndices );
	if ( c->nAttribs && c->nRestoreArrayBuf )
		real_glBindBuffer( GL_ARRAY_BUFFER, c->nRestoreArrayBuf );
	s_bInClientDraw = false;
}

// A draw that reads client memory: record it with a copy of the vertices and indices it uses.
void DrawClient( DrawCmd_t &cmd )
{
	struct Group_t { uintptr_t nBase; uint32_t nStride, nExtent; };
	Group_t groups[MAX_ATTRIBS];
	int nGroups = 0;
	int nGroupOf[MAX_ATTRIBS];
	const bool bClientIndices = !cmd.bArrays && s_nElemBuf == 0;
	const uint32_t nIndexBytes = cmd.bArrays ? 0 : TypeBytes( cmd.type );

	// the vertex range the draw reads
	uint32_t vmin, vmax;
	if ( cmd.bArrays )
	{
		vmin = cmd.start;
		vmax = cmd.start + ( cmd.count > 0 ? cmd.count - 1 : 0 );
	}
	else if ( bClientIndices && cmd.count > 0 )
	{
		vmin = 0xFFFFFFFFu;
		vmax = 0;
		if ( nIndexBytes == 2 )
		{
			const uint16_t *pi = (const uint16_t *)cmd.pIndices;
			for ( int i = 0; i < cmd.count; i++ )
			{
				uint32_t n = pi[i];
				if ( n < vmin ) vmin = n;
				if ( n > vmax ) vmax = n;
			}
		}
		else if ( nIndexBytes == 4 )
		{
			const uint32_t *pi = (const uint32_t *)cmd.pIndices;
			for ( int i = 0; i < cmd.count; i++ )
			{
				uint32_t n = pi[i];
				if ( n < vmin ) vmin = n;
				if ( n > vmax ) vmax = n;
			}
		}
		else
		{
			const uint8_t *pi = (const uint8_t *)cmd.pIndices;
			for ( int i = 0; i < cmd.count; i++ )
			{
				uint32_t n = pi[i];
				if ( n < vmin ) vmin = n;
				if ( n > vmax ) vmax = n;
			}
		}
		vmin += cmd.nBase;
		vmax += cmd.nBase;
	}
	else
	{
		vmin = cmd.start + cmd.nBase;
		vmax = cmd.end + cmd.nBase;
	}
	if ( vmax < vmin )
		vmax = vmin;
	static int s_nTightRange = -1;
	if ( s_nTightRange < 0 )
	{
		const char *pOpt = getenv( "WEBOS_TIGHT_RANGE" );
		s_nTightRange = ( pOpt && !atoi( pOpt ) ) ? 0 : 1;
	}
	if ( s_bCount && bClientIndices )
	{
		s_flSpanClient += vmax - vmin + 1;
		s_flSpanHint += cmd.end - cmd.start + 1;
		s_flCountClient += cmd.count;
		if ( vmax - vmin + 1 > s_nSpanMax )
			s_nSpanMax = vmax - vmin + 1;
	}

	// client attributes, grouped by the interleaved vertex block they live in
	cmd.nAttribs = 0;
	for ( int i = 0; i < MAX_ATTRIBS; i++ )
	{
		const ShadowAttrib_t &s = s_Attribs[i];
		if ( !s.bEnabled || !s.bClient )
			continue;
		DrawAttrib_t &a = cmd.a[cmd.nAttribs];
		a.index = i;
		a.size = s.size;
		a.type = s.type;
		a.normalized = s.normalized;
		a.stride = s.stride;
		a.pPtr = s.pPtr;
		const uint32_t nElem = TypeBytes( s.type ) * ( ( s.size >= 1 && s.size <= 4 ) ? s.size : 4 );
		const uint32_t nStride = s.stride ? (uint32_t)s.stride : nElem;
		const uintptr_t nPtr = (uintptr_t)s.pPtr;
		int g;
		for ( g = 0; g < nGroups; g++ )
		{
			if ( groups[g].nStride != nStride )
				continue;
			if ( nPtr >= groups[g].nBase && nPtr - groups[g].nBase < nStride )
			{
				if ( nPtr - groups[g].nBase + nElem > groups[g].nExtent )
					groups[g].nExtent = (uint32_t)( nPtr - groups[g].nBase ) + nElem;
				break;
			}
			if ( nPtr < groups[g].nBase && groups[g].nBase - nPtr < nStride )
			{
				groups[g].nExtent += (uint32_t)( groups[g].nBase - nPtr );
				groups[g].nBase = nPtr;
				if ( nElem > groups[g].nExtent )
					groups[g].nExtent = nElem;
				break;
			}
		}
		if ( g == nGroups )
		{
			groups[g].nBase = nPtr;
			groups[g].nStride = nStride;
			groups[g].nExtent = nElem;
			nGroups++;
		}
		nGroupOf[cmd.nAttribs] = g;
		cmd.nAttribs++;
	}

	uint64_t nBytes = bClientIndices ? ( ( (uint64_t)cmd.count * nIndexBytes + 7u ) & ~7ull ) : 0;
	uint32_t nGroupBytes[MAX_ATTRIBS];
	for ( int g = 0; g < nGroups; g++ )
	{
		uint64_t n = (uint64_t)( vmax - vmin ) * groups[g].nStride + groups[g].nExtent;
		nGroupBytes[g] = (uint32_t)n;
		nBytes += ( n + 7u ) & ~7ull;
		if ( n > MAX_CMD_PAYLOAD )
			nBytes = (uint64_t)MAX_CMD_PAYLOAD * 2;
	}

	cmd.nRestoreArrayBuf = s_nArrayBuf;
	if ( nBytes + sizeof( DrawCmd_t ) > MAX_CMD_PAYLOAD )
	{
		// too large to copy: draw straight from the caller's memory and wait for it
		auto l = [&] { ExecDraw( &cmd ); };
		RunSync( l, "client draw (large)" );
		return;
	}

	DrawCmd_t *c = (DrawCmd_t *)BeginCmd( &ExecDraw, (uint32_t)( sizeof( DrawCmd_t ) + nBytes ) );
	memcpy( c, &cmd, sizeof( DrawCmd_t ) );
	if ( bClientIndices && s_nTightRange && s_nTest != 4 && cmd.count > 0 )
	{
		// the engine's range hint covers the whole dynamic buffer; give the driver the range the
		// indices really use (already scanned above), so it does not fetch and shade the rest
		c->start = vmin - (uint32_t)cmd.nBase;
		c->end = vmax - (uint32_t)cmd.nBase;
	}
	char *pData = (char *)( c + 1 );
	uintptr_t nGroupCopy[MAX_ATTRIBS];
	for ( int g = 0; g < nGroups; g++ )
	{
		memcpy( pData, (const void *)( groups[g].nBase + (uintptr_t)vmin * groups[g].nStride ), nGroupBytes[g] );
		// address the copy would have for vertex 0
		nGroupCopy[g] = (uintptr_t)pData - (uintptr_t)vmin * groups[g].nStride;
		pData += ( nGroupBytes[g] + 7u ) & ~7u;
	}
	for ( int i = 0; i < c->nAttribs; i++ )
	{
		const int g = nGroupOf[i];
		c->a[i].pPtr = (const void *)( nGroupCopy[g] + ( (uintptr_t)cmd.a[i].pPtr - groups[g].nBase ) );
	}
	if ( bClientIndices )
	{
		memcpy( pData, cmd.pIndices, (size_t)cmd.count * nIndexBytes );
		c->pIndices = pData;
	}
	s_nStatClientDraws++;
	s_flStatCopyBytes += (double)nBytes;
	EndCmd();
}

inline bool AnyClientAttrib()
{
	for ( int i = 0; i < MAX_ATTRIBS; i++ )
	{
		if ( s_Attribs[i].bEnabled && s_Attribs[i].bClient )
			return true;
	}
	return false;
}

void custom_glDrawRangeElements( GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const GLvoid *pIndices )
{
	if ( t_bGLThread )
	{
		real_glDrawRangeElements( mode, start, end, count, type, pIndices );
		return;
	}
	if ( s_nElemBuf != 0 && !AnyClientAttrib() )
	{
		auto l = [=] { DrawElem( mode, start, end, count, type, pIndices ); };
		PushAsync( l );
		return;
	}
	DrawCmd_t cmd;
	cmd.bArrays = 0; cmd.bBaseVertex = 0; cmd.nAttribs = 0; cmd.pad = 0;
	cmd.mode = mode; cmd.start = start; cmd.end = end; cmd.count = count; cmd.type = type;
	cmd.pIndices = pIndices; cmd.nBase = 0;
	DrawClient( cmd );
}

void custom_glDrawRangeElementsBaseVertex( GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const GLvoid *pIndices, GLenum nBase )
{
	if ( t_bGLThread )
	{
		real_glDrawRangeElementsBaseVertex( mode, start, end, count, type, pIndices, nBase );
		return;
	}
	CountCmd( "draw" );
	if ( s_nElemBuf != 0 && !AnyClientAttrib() )
	{
		if ( s_bCount )
		{
			s_flSpanBuf += end - start + 1;
			s_flCountBuf += count;
		}
		auto l = [=] { DrawElemBV( mode, start, end, count, type, pIndices, nBase ); };
		PushAsync( l );
		return;
	}
	DrawCmd_t cmd;
	cmd.bArrays = 0; cmd.bBaseVertex = 1; cmd.nAttribs = 0; cmd.pad = 0;
	cmd.mode = mode; cmd.start = start; cmd.end = end; cmd.count = count; cmd.type = type;
	cmd.pIndices = pIndices; cmd.nBase = (GLint)nBase;
	DrawClient( cmd );
}

void custom_glDrawArrays( GLenum mode, GLint first, GLsizei count )
{
	if ( t_bGLThread )
	{
		real_glDrawArrays( mode, first, count );
		return;
	}
	if ( !AnyClientAttrib() )
	{
		auto l = [=] { DrawArr( mode, first, count ); };
		PushAsync( l );
		return;
	}
	DrawCmd_t cmd;
	cmd.bArrays = 1; cmd.bBaseVertex = 0; cmd.nAttribs = 0; cmd.pad = 0;
	cmd.mode = mode; cmd.start = (GLuint)first; cmd.end = 0; cmd.count = count; cmd.type = 0;
	cmd.pIndices = NULL; cmd.nBase = 0;
	DrawClient( cmd );
}

//----------------------------------------------------------------------------------------
// Calls that carry a pointer to a small block of data: record the call with a copy.
//----------------------------------------------------------------------------------------
struct Uniform4fv_t { GLint loc; GLsizei count; };
void ExecUniform4fv( void *p )
{
	Uniform4fv_t *c = (Uniform4fv_t *)p;
	if ( g_nGLTTestFlags & 32768 )	// diagnostic: measures what the driver's uniform handling costs (picture is garbage)
		return;
	real_glUniform4fv( c->loc, c->count, (const GLfloat *)( c + 1 ) );
}
void custom_glUniform4fv( GLint loc, GLsizei count, const GLfloat *pValues )
{
	if ( t_bGLThread )
	{
		real_glUniform4fv( loc, count, pValues );
		return;
	}
	if ( count <= 0 )
		return;
	if ( s_bCount )
	{
		CountCmdSlow( "glUniform4fv" );
		s_nUniformVec4 += count;
		if ( (uint32_t)count > s_nUniformMaxCount )
			s_nUniformMaxCount = count;
	}
	if ( (uint32_t)count > MAX_CMD_PAYLOAD / 16u )
	{
		sync_glUniform4fv( loc, count, pValues );
		return;
	}
	const uint32_t nBytes = (uint32_t)count * 16u;
	Uniform4fv_t *c = (Uniform4fv_t *)BeginCmd( &ExecUniform4fv, sizeof( Uniform4fv_t ) + nBytes );
	c->loc = loc;
	c->count = count;
	memcpy( c + 1, pValues, nBytes );
	EndCmd();
}

void custom_glSamplerParameterfv( GLuint sampler, GLenum pname, const GLfloat *pValues )
{
	if ( t_bGLThread || pname != GL_TEXTURE_BORDER_COLOR )
	{
		sync_glSamplerParameterfv( sampler, pname, pValues );
		return;
	}
	const GLfloat v0 = pValues[0], v1 = pValues[1], v2 = pValues[2], v3 = pValues[3];
	auto l = [=] { GLfloat v[4] = { v0, v1, v2, v3 }; real_glSamplerParameterfv( sampler, pname, v ); };
	PushAsync( l );
}

struct DrawBuffers_t { GLsizei n; GLenum bufs[8]; };
void ExecDrawBuffers( void *p )
{
	DrawBuffers_t *c = (DrawBuffers_t *)p;
	real_glDrawBuffers( c->n, c->bufs );
}
void custom_glDrawBuffers( GLsizei n, const GLenum *pBufs )
{
	if ( t_bGLThread || n < 0 || n > 8 )
	{
		sync_glDrawBuffers( n, pBufs );
		return;
	}
	DrawBuffers_t *c = (DrawBuffers_t *)BeginCmd( &ExecDrawBuffers, sizeof( DrawBuffers_t ) );
	c->n = n;
	for ( int i = 0; i < n; i++ )
		c->bufs[i] = pBufs[i];
	EndCmd();
}

struct BufferData_t { GLenum target; GLintptr offset; GLsizeiptr size; GLenum usage; };
void ExecBufferData( void *p )
{
	BufferData_t *c = (BufferData_t *)p;
	real_glBufferData( c->target, c->size, c + 1, c->usage );
}
void ExecBufferSubData( void *p )
{
	BufferData_t *c = (BufferData_t *)p;
	real_glBufferSubData( c->target, c->offset, c->size, c + 1 );
}
void custom_glBufferData( GLenum target, GLsizeiptr size, const GLvoid *pData, GLenum usage )
{
	if ( t_bGLThread )
	{
		real_glBufferData( target, size, pData, usage );
		return;
	}
	if ( !pData )
	{
		auto l = [=] { real_glBufferData( target, size, NULL, usage ); };
		PushAsync( l );
		return;
	}
	if ( size < 0 || size > MAX_COPY_BUFFER )
	{
		sync_glBufferData( target, size, pData, usage );
		return;
	}
	BufferData_t *c = (BufferData_t *)BeginCmd( &ExecBufferData, (uint32_t)( sizeof( BufferData_t ) + size ) );
	c->target = target;
	c->offset = 0;
	c->size = size;
	c->usage = usage;
	memcpy( c + 1, pData, size );
	EndCmd();
}
void custom_glBufferSubData( GLenum target, GLintptr offset, GLsizeiptr size, const GLvoid *pData )
{
	if ( t_bGLThread )
	{
		real_glBufferSubData( target, offset, size, pData );
		return;
	}
	if ( !pData || size < 0 || size > MAX_COPY_BUFFER )
	{
		sync_glBufferSubData( target, offset, size, pData );
		return;
	}
	BufferData_t *c = (BufferData_t *)BeginCmd( &ExecBufferSubData, (uint32_t)( sizeof( BufferData_t ) + size ) );
	c->target = target;
	c->offset = offset;
	c->size = size;
	c->usage = 0;
	memcpy( c + 1, pData, size );
	EndCmd();
}

//----------------------------------------------------------------------------------------
// Occlusion queries: the engine polls the results every frame. The GL thread collects them
// and the engine reads them from a table, so the poll does not have to wait for the queue.
//----------------------------------------------------------------------------------------
enum { MAX_QUERY_ID = 4096 };
struct QueryShadow_t
{
	uint32_t nGen;						// producer: bumped by each glBeginQuery
	std::atomic<uint32_t> nReadyGen;	// GL thread: generation the stored result belongs to
	uint32_t nResult;
};
QueryShadow_t s_Queries[MAX_QUERY_ID];
GLuint s_nActiveQuery = 0;
struct PendingQuery_t { GLuint id; uint32_t nGen; };
PendingQuery_t s_PendingQueries[MAX_QUERY_ID];	// GL thread only; an id is in it at most once (glBeginQuery removes it), so it cannot overflow
int s_nPendingQueries = 0;

void RemovePendingQuery( GLuint id )
{
	for ( int i = 0; i < s_nPendingQueries; )
	{
		if ( s_PendingQueries[i].id == id )
			s_PendingQueries[i] = s_PendingQueries[--s_nPendingQueries];
		else
			i++;
	}
}

void PollQueries()
{
	for ( int i = 0; i < s_nPendingQueries; )
	{
		const GLuint id = s_PendingQueries[i].id;
		GLuint nAvailable = 0;
		real_glGetQueryObjectuiv( id, GL_QUERY_RESULT_AVAILABLE, &nAvailable );
		if ( nAvailable )
		{
			GLuint nResult = 0;
			real_glGetQueryObjectuiv( id, GL_QUERY_RESULT, &nResult );
			s_Queries[id].nResult = nResult;
			s_Queries[id].nReadyGen.store( s_PendingQueries[i].nGen );
			s_PendingQueries[i] = s_PendingQueries[--s_nPendingQueries];
		}
		else
			i++;
	}
}

void custom_glBeginQuery( GLenum target, GLuint id )
{
	if ( t_bGLThread )
	{
		real_glBeginQuery( target, id );
		return;
	}
	if ( id < MAX_QUERY_ID )
	{
		if ( ++s_Queries[id].nGen == 0 )
			s_Queries[id].nGen = 1;
	}
	s_nActiveQuery = id;
	// Results are polled once per frame after the swap (GLT_FrameEnd): polling a query that ended earlier in the same
	// frame makes Mali flush the render pass. Diagnostic flag 32 polls here instead.
	auto l = [=] { RemovePendingQuery( id ); if ( g_nGLTTestFlags & 32 ) PollQueries(); real_glBeginQuery( target, id ); };
	PushAsync( l );
}

void custom_glEndQuery( GLenum target )
{
	if ( t_bGLThread )
	{
		real_glEndQuery( target );
		return;
	}
	const GLuint id = s_nActiveQuery;
	const uint32_t nGen = ( id < MAX_QUERY_ID ) ? s_Queries[id].nGen : 0;
	s_nActiveQuery = 0;
	auto l = [=]
	{
		real_glEndQuery( target );
		if ( id && id < MAX_QUERY_ID )
		{
			s_PendingQueries[s_nPendingQueries].id = id;
			s_PendingQueries[s_nPendingQueries].nGen = nGen;
			s_nPendingQueries++;
		}
	};
	PushAsync( l );
}

void custom_glGetQueryObjectuiv( GLuint id, GLenum pname, GLuint *pOut )
{
	if ( !t_bGLThread && id < MAX_QUERY_ID && s_Queries[id].nGen != 0 )
	{
		const bool bReady = ( s_Queries[id].nReadyGen.load() == s_Queries[id].nGen );
		if ( pname == GL_QUERY_RESULT_AVAILABLE )
		{
			*pOut = bReady ? 1 : 0;
			return;
		}
		if ( pname == GL_QUERY_RESULT && bReady )
		{
			*pOut = s_Queries[id].nResult;
			return;
		}
	}
	sync_glGetQueryObjectuiv( id, pname, pOut );
}

void custom_glDeleteQueries( GLsizei n, const GLuint *pIds )
{
	if ( t_bGLThread || n != 1 )
	{
		sync_glDeleteQueries( n, pIds );
		return;
	}
	const GLuint id = pIds[0];
	if ( id < MAX_QUERY_ID )
		s_Queries[id].nGen = 0;
	// the result generation is reset too (on the GL thread, in order): GL may hand the same id out again, and its first
	// poll must not see this query's stored result as ready
	auto l = [=] { RemovePendingQuery( id ); if ( id < MAX_QUERY_ID ) s_Queries[id].nReadyGen.store( 0 ); GLuint n1 = id; real_glDeleteQueries( 1, &n1 ); };
	PushAsync( l );
}

//----------------------------------------------------------------------------------------
// The GL thread
//----------------------------------------------------------------------------------------
bool s_bThreadReady = false;	// set by the GL thread before s_semStarted: it has a usable context

void *ThreadMain( void * )
{
	t_bGLThread = 1;
	if ( s_pfnThreadInit )
		s_pfnThreadInit( s_pThreadInitArg );
	// no current context (pfnInit could not take it): GL_VERSION reads as NULL; give up, GLT_Start falls back
	s_bThreadReady = ( gGL->glGetString( GL_VERSION ) != NULL );
	sem_post( &s_semStarted );
	if ( !s_bThreadReady )
		return NULL;

	uint32_t rd = 0;
	for ( ;; )
	{
		uint32_t w = s_nWrite.load( std::memory_order_acquire );
		if ( rd == w )
		{
			int nSpins = 0;
			while ( ( w = s_nWrite.load( std::memory_order_acquire ) ) == rd && ++nSpins < IDLE_SPINS )
			{
			}
			if ( w == rd )
			{
				double flSleepStart = Plat_FloatTime();
				s_nStatSleeps++;
				s_nSleeping.store( 1 );
				if ( s_nWrite.load() == rd )
					sem_wait( &s_semWake );
				else if ( !s_nSleeping.exchange( 0 ) )
					sem_wait( &s_semWake );		// a wake-up is already on its way: consume it
				{
					const double flSlept = Plat_FloatTime() - flSleepStart;
					s_flStatSleepTime += flSlept;
				}
				continue;
			}
		}
		while ( rd != w )
		{
			CmdHdr *pHdr = (CmdHdr *)( s_pRing + ( rd & RING_MASK ) );
			if ( pHdr->exec )
				pHdr->exec( pHdr + 1 );
			rd += pHdr->size;
			s_nRead.store( rd, std::memory_order_release );
		}
	}
	return NULL;
}

struct Callback_t { void ( *fn )( void * ); };
void ExecCallback( void *p )
{
	Callback_t *c = (Callback_t *)p;
	c->fn( c + 1 );
}

} // namespace

//----------------------------------------------------------------------------------------
// webOS: GPU job timeline (diagnostic). With the kbase r56p0 kernel driver, KBASE_IOCTL_KINSTR_JM_FD on libmali's
// /dev/mali0 descriptor gives a reader of this process's GPU job (atom) state changes, stamped with
// CLOCK_MONOTONIC_RAW. On the same clock the GL thread records the calls that end or start a render pass (framebuffer
// binds, blits, clears, flushes, read-backs, the swap) and the renderer's markers (WebOS_GpuTLMark). Together they give
// per-frame, per-pass GPU times.
// Start: write a frame count (optionally followed by "split") to /tmp/gputl; the result goes to /tmp/gputl.out.
// The stock r9p0 kernel driver has no such ioctl: it reports "unsupported" once. While off, only a flag is tested.
//----------------------------------------------------------------------------------------
#include <fcntl.h>
#include <poll.h>
#include <dirent.h>
#include "tier1/strtools.h"
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <thread>

namespace
{
enum { EV_BINDFB = 1, EV_BLIT, EV_FLUSH, EV_CLEAR, EV_READPIX, EV_SWAP0, EV_SWAP1, EV_MARK0, EV_MARK1, EV_FINISH };
struct TLEvent_t { uint64_t t; uint32_t type; uint32_t arg; char name[32]; };
struct TLAtom_t { uint64_t t; int8_t state; uint8_t atom; uint8_t flags; uint8_t res; uint8_t data[4]; };
union KinstrJmFd_t { struct { uint16_t count; uint8_t pad[6]; } in; struct { uint16_t size; uint8_t version; uint8_t pad[5]; } out; };
#define WEBOS_KBASE_IOCTL_KINSTR_JM_FD _IOWR( 0x80, 51, KinstrJmFd_t )

bool s_bTL = false;					// recording (GL thread)
bool s_bTLSplit = false;			// split mode: a glFlush at every marker, so each marked stage is its own GPU job (adds pass reloads)
int s_fdTL = -1;					// kinstr_jm reader
int s_nTLRecSize = 16;
int s_nTLFramesLeft = 0, s_nTLFrames = 0;
TLEvent_t *s_pTLEv = NULL; int s_nTLEv = 0;
TLAtom_t *s_pTLAt = NULL; int s_nTLAt = 0;
enum { TL_MAX_EV = 400000, TL_MAX_AT = 400000 };

void ( *orig_glBindFramebuffer )( GLenum, GLuint ) = NULL;
void ( *orig_glBlitFramebuffer )( GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum ) = NULL;
void ( *orig_glFlush )( void ) = NULL;
void ( *orig_glFinish )( void ) = NULL;
void ( *orig_glClear )( GLbitfield ) = NULL;
void ( *orig_glReadPixels )( GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void * ) = NULL;

inline uint64_t TLNow()
{
	struct timespec ts;
	clock_gettime( CLOCK_MONOTONIC_RAW, &ts );
	return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

inline void TLAdd( uint32_t type, uint32_t arg, const char *pName = NULL )
{
	if ( !s_bTL || s_nTLEv >= TL_MAX_EV )
		return;
	TLEvent_t &e = s_pTLEv[s_nTLEv++];
	e.t = TLNow();
	e.type = type;
	e.arg = arg;
	e.name[0] = 0;
	if ( pName )
	{
		size_t n = 0;
		while ( n < sizeof( e.name ) - 1 && pName[n] )
		{
			e.name[n] = ( pName[n] == ' ' ) ? '_' : pName[n];	// one token in the dump
			n++;
		}
		e.name[n] = 0;
	}
}

void rec_glBindFramebuffer( GLenum target, GLuint fb ) { TLAdd( EV_BINDFB, fb | ( target == GL_READ_FRAMEBUFFER ? 0x80000000u : 0 ) ); orig_glBindFramebuffer( target, fb ); }
void rec_glBlitFramebuffer( GLint a, GLint b, GLint c, GLint d, GLint e, GLint f, GLint g, GLint h, GLbitfield i, GLenum j ) { TLAdd( EV_BLIT, (uint32_t)( ( g - e ) & 0xffff ) | ( (uint32_t)( ( h - f ) & 0xffff ) << 16 ) ); orig_glBlitFramebuffer( a, b, c, d, e, f, g, h, i, j ); }
void rec_glFlush() { TLAdd( EV_FLUSH, 0 ); orig_glFlush(); }
void rec_glFinish() { TLAdd( EV_FINISH, 0 ); orig_glFinish(); }
void rec_glClear( GLbitfield m ) { TLAdd( EV_CLEAR, m ); orig_glClear( m ); }
void rec_glReadPixels( GLint a, GLint b, GLsizei c, GLsizei d, GLenum e, GLenum f, void *g ) { TLAdd( EV_READPIX, (uint32_t)( c * d ) ); orig_glReadPixels( a, b, c, d, e, f, g ); }

void TLInstallHooks()
{
	// the GL thread calls through real_*: put the recorders in front (they only record while s_bTL)
	orig_glBindFramebuffer = real_glBindFramebuffer; if ( orig_glBindFramebuffer ) real_glBindFramebuffer = &rec_glBindFramebuffer;
	orig_glBlitFramebuffer = real_glBlitFramebuffer; if ( orig_glBlitFramebuffer ) real_glBlitFramebuffer = &rec_glBlitFramebuffer;
	orig_glFlush = real_glFlush; if ( orig_glFlush ) real_glFlush = &rec_glFlush;
	orig_glFinish = real_glFinish; if ( orig_glFinish ) real_glFinish = &rec_glFinish;
	orig_glClear = real_glClear; if ( orig_glClear ) real_glClear = &rec_glClear;
	orig_glReadPixels = real_glReadPixels; if ( orig_glReadPixels ) real_glReadPixels = &rec_glReadPixels;
}

int TLFindMaliFd()
{
	DIR *d = opendir( "/proc/self/fd" );
	if ( !d )
		return -1;
	int fd = -1;
	while ( struct dirent *de = readdir( d ) )
	{
		char szPath[64], szLink[64];
		snprintf( szPath, sizeof( szPath ), "/proc/self/fd/%s", de->d_name );
		ssize_t n = readlink( szPath, szLink, sizeof( szLink ) - 1 );
		if ( n <= 0 )
			continue;
		szLink[n] = 0;
		if ( !strcmp( szLink, "/dev/mali0" ) )
		{
			fd = atoi( de->d_name );
			break;
		}
	}
	closedir( d );
	return fd;
}

void TLDrain()
{
	if ( s_fdTL < 0 )
		return;
	char buf[16384];
	for ( ;; )
	{
		struct pollfd p = { s_fdTL, POLLIN, 0 };
		if ( poll( &p, 1, 0 ) <= 0 || !( p.revents & POLLIN ) )
			break;
		ssize_t n = read( s_fdTL, buf, sizeof( buf ) - ( sizeof( buf ) % s_nTLRecSize ) );
		if ( n <= 0 )
			break;
		for ( ssize_t o = 0; o + s_nTLRecSize <= n; o += s_nTLRecSize )
			if ( s_nTLAt < TL_MAX_AT )
				memcpy( &s_pTLAt[s_nTLAt++], buf + o, sizeof( TLAtom_t ) );
	}
}

void TLWriteOut( TLEvent_t *pEv, int nEv, TLAtom_t *pAt, int nAt, int nFrames )
{
	FILE *f = fopen( "/tmp/gputl.out.tmp", "w" );
	if ( f )
	{
		fprintf( f, "GPUTL frames %d events %d atoms %d\n", nFrames, nEv, nAt );
		for ( int i = 0; i < nEv; i++ )
			fprintf( f, "E %llu %u %u %s\n", (unsigned long long)pEv[i].t, pEv[i].type, pEv[i].arg, pEv[i].name[0] ? pEv[i].name : "-" );
		for ( int i = 0; i < nAt; i++ )
			fprintf( f, "A %llu %d %u %u %u\n", (unsigned long long)pAt[i].t, pAt[i].state, pAt[i].atom, pAt[i].data[0], pAt[i].flags );
		fclose( f );
		rename( "/tmp/gputl.out.tmp", "/tmp/gputl.out" );
	}
	printf( "GPUTL wrote %d frames, %d events, %d atom state changes to /tmp/gputl.out at %.2f\n", nFrames, nEv, nAt, Plat_FloatTime() );
	free( pEv );
	free( pAt );
}

void TLStop()
{
	TLDrain();
	s_bTL = false;
	g_nWebOSGpuTL &= ~1;	// bit 2 belongs to the draw logger (glmgr_flush.inl)
	if ( s_fdTL >= 0 )
		close( s_fdTL );
	s_fdTL = -1;
	// the dump (tens of thousands of lines) is written on a low-priority thread: on the GL thread it stalls frames
	printf( "GPUTL stopped at %.2f, writing in the background\n", Plat_FloatTime() );
	TLEvent_t *pEv = s_pTLEv; TLAtom_t *pAt = s_pTLAt;
	const int nEv = s_nTLEv, nAt = s_nTLAt, nFrames = s_nTLFrames;
	s_pTLEv = NULL; s_pTLAt = NULL;
	unlink( "/tmp/gputl" );
	std::thread( [pEv, nEv, pAt, nAt, nFrames]() {
		// a new thread inherits the GL thread's affinity: move it to core 0, which every system has (the engine
		// places its own threads elsewhere, see engine/host.cpp); failure is harmless
		cpu_set_t set; CPU_ZERO( &set ); CPU_SET( 0, &set );
		sched_setaffinity( 0, sizeof( set ), &set );
		setpriority( PRIO_PROCESS, 0, 19 );
		TLWriteOut( pEv, nEv, pAt, nAt, nFrames );
	} ).detach();
}

void TLStart( int nFrames, bool bSplit )
{
	unlink( "/tmp/gputl" );
	const int fdMali = TLFindMaliFd();
	if ( fdMali < 0 )
	{
		printf( "GPUTL: no /dev/mali0 descriptor in this process\n" );
		return;
	}
	KinstrJmFd_t u;
	memset( &u, 0, sizeof( u ) );
	u.in.count = 16384;	// kernel ring of atom state changes (power of two); drained every frame
	const int fd = ioctl( fdMali, WEBOS_KBASE_IOCTL_KINSTR_JM_FD, &u );
	if ( fd < 0 )
	{
		printf( "GPUTL: job timeline unsupported by this kernel driver (needs kbase r56p0; errno %d)\n", errno );
		return;
	}
	s_fdTL = fd;
	s_nTLRecSize = u.out.size ? u.out.size : 16;
	if ( u.out.version != 0 && u.out.version != 1 )
		printf( "GPUTL: note: record version %d\n", u.out.version );
	s_pTLEv = (TLEvent_t *)malloc( sizeof( TLEvent_t ) * TL_MAX_EV );
	s_pTLAt = (TLAtom_t *)malloc( sizeof( TLAtom_t ) * TL_MAX_AT );
	if ( !s_pTLEv || !s_pTLAt )
	{
		free( s_pTLEv ); free( s_pTLAt ); s_pTLEv = NULL; s_pTLAt = NULL;
		close( fd ); s_fdTL = -1;
		return;
	}
	s_nTLEv = s_nTLAt = 0;
	s_nTLFrames = 0;
	s_nTLFramesLeft = nFrames;
	s_bTL = true;
	s_bTLSplit = bSplit;
	g_nWebOSGpuTL |= 1;
	printf( "GPUTL recording %d frames%s (record size %d, version %d) from %.2f\n", nFrames, bSplit ? ", split at markers" : "", s_nTLRecSize, u.out.version, Plat_FloatTime() );
}

void TLMarkCb( void *p )
{
	const char *pData = (const char *)p;
	TLAdd( pData[0] ? EV_MARK0 : EV_MARK1, 0, pData + 1 );
	if ( s_bTL && s_bTLSplit && real_glFinish )
		real_glFinish();	// glFlush leaves the fragment job pending; finishing ends the pass
}
} // namespace

// renderer markers (shaderapi PIX events): queued in order with the GL commands
FILE *g_pWebOSDrawLog;	// the draw logger's file while it runs (glmgr_flush.inl)
void WebOS_GpuTLMark( int bBegin, const char *pName )
{
	if ( !g_nWebOSGpuTL )
		return;
	if ( g_pWebOSDrawLog )
		fprintf( g_pWebOSDrawLog, "%.4f MARK%s %s\n", Plat_FloatTime(), bBegin ? "+" : "-", pName ? pName : "" );
	if ( !( g_nWebOSGpuTL & 1 ) )
		return;
	char buf[33];
	buf[0] = bBegin ? 1 : 0;
	V_strncpy( buf + 1, pName ? pName : "", 32 );
	GLT_PushCallback( &TLMarkCb, buf, sizeof( buf ) );
}

// GL thread, around the swap (glmgr.cpp): bAfter 0 = about to swap, 1 = swap returned
void WebOS_GpuTLSwap( int bAfter )
{
	if ( !bAfter )
	{
		TLAdd( EV_SWAP0, 0 );
		return;
	}
	if ( s_bTL )
	{
		TLAdd( EV_SWAP1, s_nTLFrames );
		TLDrain();
		s_nTLFrames++;
		if ( --s_nTLFramesLeft <= 0 )
			TLStop();
		return;
	}
	static int s_nPoll = 0;
	if ( ++s_nPoll < 30 )
		return;
	s_nPoll = 0;
	FILE *f = fopen( "/tmp/gputl", "r" );
	if ( !f )
		return;
	int n = 0;
	char szMode[16] = "";
	if ( fscanf( f, "%d %15s", &n, szMode ) < 1 || n <= 0 )
		n = 600;
	fclose( f );
	TLStart( n > 20000 ? 20000 : n, !strcmp( szMode, "split" ) );
}


//----------------------------------------------------------------------------------------
// webOS wl_mali presentation (appframework/webos_wlmali.inl): framebuffer 0 is virtual. While g_nWebOSWinFBO is set,
// binding 0 binds the current compositor buffer's FBO instead. Its row 0 is the top of the screen (a window surface's
// is the bottom), so blits into it have their destination Y range swapped.
//----------------------------------------------------------------------------------------
namespace
{
void ( *wm_glBindFramebuffer )( GLenum, GLuint ) = NULL;
void ( *wm_glBlitFramebuffer )( GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum ) = NULL;
bool s_bWMDrawWin = false;
void map_glBindFramebuffer( GLenum target, GLuint fb )
{
	const GLuint win = g_nWebOSWinFBO;
	if ( win )
	{
		if ( fb == 0 )
			fb = win;
		if ( target != GL_READ_FRAMEBUFFER )
			s_bWMDrawWin = ( fb == win );
	}
	wm_glBindFramebuffer( target, fb );
}
void map_glBlitFramebuffer( GLint a, GLint b, GLint c, GLint d, GLint e, GLint f, GLint g, GLint h, GLbitfield i, GLenum j )
{
	if ( g_nWebOSWinFBO && s_bWMDrawWin )
	{
		GLint t = f; f = h; h = t;
	}
	wm_glBlitFramebuffer( a, b, c, d, e, f, g, h, i, j );
}
void WMInstallHooks()
{
	wm_glBindFramebuffer = real_glBindFramebuffer; if ( wm_glBindFramebuffer ) real_glBindFramebuffer = &map_glBindFramebuffer;
	wm_glBlitFramebuffer = real_glBlitFramebuffer; if ( wm_glBlitFramebuffer ) real_glBlitFramebuffer = &map_glBlitFramebuffer;
}
} // namespace
//----------------------------------------------------------------------------------------
// Public interface
//----------------------------------------------------------------------------------------
bool GLT_Active()
{
	return s_bActive;
}

bool GLT_OnGLThread()
{
	return t_bGLThread != 0;
}

void GLT_PushCallback( void ( *fn )( void * ), const void *pData, int nBytes )
{
	if ( !s_bActive || t_bGLThread )
	{
		// run in place, on a copy like the queued form does
		char buf[256];
		char *pCopy = ( nBytes > (int)sizeof( buf ) ) ? (char *)malloc( nBytes ) : buf;
		if ( !pCopy )
			return;
		if ( nBytes > 0 )
			memcpy( pCopy, pData, nBytes );
		fn( pCopy );
		if ( pCopy != buf )
			free( pCopy );
		return;
	}
	Callback_t *c = (Callback_t *)BeginCmd( &ExecCallback, (uint32_t)( sizeof( Callback_t ) + nBytes ) );
	c->fn = fn;
	if ( nBytes > 0 )
		memcpy( c + 1, pData, nBytes );
	EndCmd();
}

void GLT_RunSync( void ( *fn )( void * ), void *pArg, const char *pName )
{
	if ( !s_bActive || t_bGLThread )
	{
		fn( pArg );
		return;
	}
	RunSyncRaw( fn, pArg, pName );
}

// Ends recording: the GL thread finishes the queue and releases the context, and the function table goes back to the
// direct entry points. The caller makes the context current on its own thread if it still needs it. Also runs from
// atexit(): a context left current on another thread makes the driver teardown wait forever.
static void ( *s_pfnRelease )( void * ) = NULL;
static void *s_pReleaseArg = NULL;
void GLT_Stop()
{
	if ( !s_bActive || t_bGLThread )
		return;
	auto l = []
	{
		real_glFinish();
		if ( s_pfnRelease )
			s_pfnRelease( s_pReleaseArg );
	};
	RunSync( l, "stop" );
	s_bActive = false;
#define GL_EXT( x, glmajor, glminor )
#define GL_FUNC( ext, req, ret, fn, arg, call ) if ( real_##fn ) gGL->fn.Force( real_##fn );
#define GL_FUNC_VOID( ext, req, fn, arg, call ) if ( real_##fn ) gGL->fn.Force( real_##fn );
#include "togles/glfuncs.inl"
#undef GL_FUNC_VOID
#undef GL_FUNC
#undef GL_EXT
	printf( "WEBOS GL thread stopped\n" );
	fflush( stdout );
}

void GLT_SetRelease( void ( *pfnRelease )( void * ), void *pArg )
{
	s_pfnRelease = pfnRelease;
	s_pReleaseArg = pArg;
}

void GLT_Finish()
{
	if ( !s_bActive || t_bGLThread )
		return;
	auto l = [] {};
	RunSync( l, "finish" );
}

void GLT_FrameEnd()
{
	PollQueries();
}

// periodic statistics lines are only printed while webos_stats is on
#define WEBOS_STATPRINTF( ... ) do { if ( g_WebOSTraceVals[5] != 0.0 ) printf( __VA_ARGS__ ); } while ( 0 )
// Called on the GL thread once per statistics window.
void GLT_FrameStats( int nFrames )
{
	static double s_flCpuStart = 0;
	struct timespec ts;
	clock_gettime( CLOCK_THREAD_CPUTIME_ID, &ts );
	double flCpu = ts.tv_sec + ts.tv_nsec * 1e-9;
	float f = 1.0f / ( nFrames > 0 ? nFrames : 1 );
	char szSync[512];
	szSync[0] = 0;
	int n = s_nSyncNames;
	for ( int i = 0; i < n && strlen( szSync ) < sizeof( szSync ) - 64; i++ )
	{
		snprintf( szSync + strlen( szSync ), 60, " %s x%.1f", s_SyncNames[i].pName, s_SyncNames[i].nCount * f );
		s_SyncNames[i].nCount = 0;
	}
	s_nSyncNames = 0;
	WEBOS_STATPRINTF( "GLTHREAD cpu %.2f ms/frame, asleep %.2f ms in %.1f sleeps, %.0f commands, %.1f client-array draws (%.1f KB copied), ring full %.1f, %.1f sync calls per frame:%s\n",
		(float)( ( flCpu - s_flCpuStart ) * f * 1000.0 ), (float)( s_flStatSleepTime * f * 1000.0 ), s_nStatSleeps * f, s_nStatCmds * f, s_nStatClientDraws * f,
		(float)( s_flStatCopyBytes * f / 1024.0 ), s_nStatFull * f, s_nStatSync * f, szSync );
	s_nStatSleeps = s_nStatFull = 0;
	if ( s_bCount )
	{
		WEBOS_STATPRINTF( "GLTCOUNT per frame: uniform4fv vec4s %.0f (largest call %u)", s_nUniformVec4 * f, s_nUniformMaxCount );
		for ( int i = 0; i < s_nCmdCounts; i++ )
			WEBOS_STATPRINTF( ", %s %.1f", s_CmdCounts[i].pName, s_CmdCounts[i].nCount * f );	// same gate as the line's start
		WEBOS_STATPRINTF( "\n" );
		s_nCmdCounts = 0;
		printf( "GLTSPAN per frame: client-index draws span %.0f verts (engine hint %.0f, largest %u) for %.0f indices; buffer draws hint span %.0f verts for %.0f indices\n",
			s_flSpanClient * f, s_flSpanHint * f, s_nSpanMax, s_flCountClient * f, s_flSpanBuf * f, s_flCountBuf * f );
		s_flSpanClient = s_flCountClient = s_flSpanBuf = s_flCountBuf = s_flSpanHint = 0;
		s_nSpanMax = 0;
		s_nUniformVec4 = s_nUniformMaxCount = 0;
	}
	s_bCount = ( access( "/tmp/glt_count", F_OK ) == 0 );
	{
		int nTest = 0;
		FILE *fp = fopen( "/tmp/glt_test", "r" );
		if ( fp )
		{
			int nFlags = 0;
			if ( fscanf( fp, "%d %d", &nTest, &nFlags ) < 1 )
				nTest = 0;
			g_nGLTTestFlags = nFlags;
			fclose( fp );
		}
		if ( !fp )
			g_nGLTTestFlags = 0;
		s_nTest = nTest;
	}
	s_flStatSleepTime = 0;
	s_flCpuStart = flCpu;
	s_nStatCmds = s_nStatSync = s_nStatClientDraws = 0;
	s_flStatCopyBytes = 0;
}

// Starts the GL thread. The caller must own the GL context and have released it from its
// own thread; pfnInit runs on the new thread and must make the context current there.
bool GLT_Start( void ( *pfnInit )( void * ), void *pArg )
{
	if ( s_bActive )
		return true;
	// one start per process: after GLT_Stop the old thread still exists and the hooks below are already in the table
	static bool s_bStarted = false;
	if ( s_bStarted )
		return false;
	s_bStarted = true;
	s_pRing = (char *)malloc( RING_SIZE );
	if ( !s_pRing )
		return false;
	memset( s_Attribs, 0, sizeof( s_Attribs ) );
	sem_init( &s_semWake, 0, 0 );
	sem_init( &s_semStarted, 0, 0 );
	s_pfnThreadInit = pfnInit;
	s_pThreadInitArg = pArg;
	if ( pthread_create( &s_Thread, NULL, &ThreadMain, NULL ) != 0 )
	{
		free( s_pRing );
		s_pRing = NULL;
		return false;
	}
	pthread_setname_np( s_Thread, "GLThread" );
	while ( sem_wait( &s_semStarted ) != 0 && errno == EINTR )
	{
	}
	if ( !s_bThreadReady )
	{
		// the thread could not take the context and has ended; the caller makes it current again on its own thread
		pthread_join( s_Thread, NULL );
		free( s_pRing );
		s_pRing = NULL;
		printf( "WEBOS GL thread: no GL context on the new thread, running without it\n" );
		return false;
	}

#define GL_EXT( x, glmajor, glminor )
#define GL_FUNC( ext, req, ret, fn, arg, call ) \
	real_##fn = gGL->fn.Pointer(); \
	if ( real_##fn ) \
		gGL->fn.Force( &sync_##fn );
#define GL_FUNC_VOID( ext, req, fn, arg, call ) \
	real_##fn = gGL->fn.Pointer(); \
	if ( real_##fn ) \
		gGL->fn.Force( &sync_##fn );
#include "togles/glfuncs.inl"
#undef GL_FUNC_VOID
#undef GL_FUNC
#undef GL_EXT

#define GLT_ASYNC( fn ) if ( real_##fn ) gGL->fn.Force( &async_##fn );
#define GLT_CUSTOM( fn ) if ( real_##fn ) gGL->fn.Force( &custom_##fn );
	// state changes that take only values
	GLT_ASYNC( glActiveTexture )
	GLT_ASYNC( glBindTexture )
	GLT_ASYNC( glBindSampler )	// must stay async: a sync bind drains the queue
	GLT_ASYNC( glSamplerParameteri )
	GLT_ASYNC( glSamplerParameterf )
	GLT_ASYNC( glTexParameteri )
	GLT_ASYNC( glBlendColor )
	GLT_ASYNC( glBlendEquation )
	GLT_ASYNC( glBlendFunc )
	GLT_ASYNC( glClear )
	GLT_ASYNC( glClearColor )
	GLT_ASYNC( glClearDepthf )
	GLT_ASYNC( glClearStencil )
	GLT_ASYNC( glColorMask )
	GLT_ASYNC( glDepthFunc )
	GLT_ASYNC( glDepthMask )
	GLT_ASYNC( glDepthRangef )
	GLT_ASYNC( glDisable )
	GLT_ASYNC( glEnable )
	GLT_ASYNC( glFlush )
	GLT_ASYNC( glFrontFace )
	GLT_ASYNC( glPixelStorei )
	GLT_ASYNC( glPolygonOffset )
	GLT_ASYNC( glReadBuffer )
	GLT_ASYNC( glScissor )
	GLT_ASYNC( glStencilFunc )
	GLT_ASYNC( glStencilMask )
	GLT_ASYNC( glStencilOp )
	GLT_ASYNC( glStencilOpSeparate )
	GLT_ASYNC( glStencilFuncSeparate )
	GLT_ASYNC( glUniform1i )
	GLT_ASYNC( glUniform1f )
	GLT_ASYNC( glUseProgram )
	GLT_ASYNC( glViewport )
	GLT_ASYNC( glBindFramebuffer )
	GLT_ASYNC( glBindRenderbuffer )
	GLT_ASYNC( glFramebufferRenderbuffer )
	GLT_ASYNC( glFramebufferTexture2D )
	GLT_ASYNC( glBlitFramebuffer )
	// calls with data or client-memory semantics
	GLT_CUSTOM( glBindBuffer )
	GLT_CUSTOM( glEnableVertexAttribArray )
	GLT_CUSTOM( glDisableVertexAttribArray )
	GLT_CUSTOM( glVertexAttribPointer )
	GLT_CUSTOM( glDrawRangeElements )
	GLT_CUSTOM( glDrawRangeElementsBaseVertex )
	GLT_CUSTOM( glDrawArrays )
	GLT_CUSTOM( glUniform4fv )
	GLT_CUSTOM( glSamplerParameterfv )
	GLT_CUSTOM( glDrawBuffers )
	GLT_CUSTOM( glBufferData )
	GLT_CUSTOM( glBufferSubData )
	GLT_CUSTOM( glBeginQuery )
	GLT_CUSTOM( glEndQuery )
	GLT_CUSTOM( glGetQueryObjectuiv )
	GLT_CUSTOM( glDeleteQueries )
#undef GLT_ASYNC
#undef GLT_CUSTOM

	WMInstallHooks();	// virtual framebuffer 0 for wl_mali presentation (inactive unless g_nWebOSWinFBO)
	TLInstallHooks();	// GPU job timeline recorders (inactive until /tmp/gputl)

	s_bActive = true;
	atexit( &GLT_Stop );
	{
		// start from a known vertex array state: nothing enabled, no client pointers
		auto l = [] { for ( int i = 0; i < MAX_ATTRIBS; i++ ) real_glDisableVertexAttribArray( i ); };
		RunSync( l, "start" );
	}
	printf( "WEBOS GL thread started\n" );
	return true;
}

#endif // PLATFORM_WEBOS
