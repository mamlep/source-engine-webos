//========= Copyright Valve Corporation, All rights reserved. ============//
//                       TOGL CODE LICENSE
//
//  Copyright 2011-2014 Valve Corporation
//  All Rights Reserved.
//
//  Permission is hereby granted, free of charge, to any person obtaining a copy
//  of this software and associated documentation files (the "Software"), to deal
//  in the Software without restriction, including without limitation the rights
//  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
//  copies of the Software, and to permit persons to whom the Software is
//  furnished to do so, subject to the following conditions:
//
//  The above copyright notice and this permission notice shall be included in
//  all copies or substantial portions of the Software.
//
//  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
//  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
//  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
//  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
//  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
//  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
//  THE SOFTWARE.
//
// cglmprogram.cpp
//
//===============================================================================

#include "togles/rendermechanism.h"

#include "filesystem.h"
#include "tier1/fmtstr.h"
#include "tier1/KeyValues.h"
#include "tier0/fasttimer.h"

#if GLMDEBUG && defined( _MSC_VER )
#include <direct.h>
#endif

// memdbgon -must- be the last include file in a .cpp file.
#include "tier0/memdbgon.h"

#if GLMDEBUG
#define GLM_FREE_SHADER_TEXT 0
#else
#define GLM_FREE_SHADER_TEXT 1
#endif

//===============================================================================

ConVar	gl_shaderpair_cacherows_lg2( "gl_paircache_rows_lg2", "10");		// 10 is minimum
ConVar	gl_shaderpair_cacheways_lg2( "gl_paircache_ways_lg2", "5");		// 5 is minimum
ConVar	gl_shaderpair_cachelog( "gl_shaderpair_cachelog", "0" );

static CCycleCount	gShaderCompileTime;
static int			gShaderCompileCount = 0;
static CCycleCount	gShaderCompileQueryTime;
static CCycleCount	gShaderLinkTime;
static int			gShaderLinkCount = 0;
static CCycleCount	gShaderLinkQueryTime;

#ifdef PLATFORM_WEBOS
//===============================================================================
// Persistent GL program binary cache (files: see WebOS_PackLoad). Entry = GLenum binaryFormat + driver binary;
// key = FNV-1a 64 of GL_VERSION, GL_RENDERER, both GLSL texts and the active text passes (WebOS_ProgramKey), so a
// driver update just misses. A binary the driver rejects is dropped and the program relinked.
#include <sys/stat.h>

#ifndef GL_PROGRAM_BINARY_RETRIEVABLE_HINT
#define GL_PROGRAM_BINARY_RETRIEVABLE_HINT 0x8257
#endif
#ifndef GL_PROGRAM_BINARY_LENGTH
#define GL_PROGRAM_BINARY_LENGTH 0x8741
#endif

extern void *VoidFnPtrLookup_GlMgr( const char *fn, bool &okay, const bool bRequired, void *fallback );

typedef void ( *PFN_ProgramBinary )( GLuint, GLenum, const void *, GLsizei );
typedef void ( *PFN_GetProgramBinary )( GLuint, GLsizei, GLsizei *, GLenum *, void * );
typedef void ( *PFN_ProgramParameteri )( GLuint, GLenum, GLint );
#include "glthread.h"
#include <mutex>
#include <thread>
#include <atomic>
#include "vpklib/packedstore.h"
#include <map>
#include <set>
#include <vector>
#include <string>
static PFN_ProgramBinary s_pfnProgramBinary;
static PFN_GetProgramBinary s_pfnGetProgramBinary;
static PFN_ProgramParameteri s_pfnProgramParameteri;
static char s_szBinCacheDir[512];
static bool s_bBinCacheInit;
static void WebOS_PackLoad();

static void WebOS_BinCacheInit()
{
	if ( s_bBinCacheInit )
		return;
	s_bBinCacheInit = true;
	bool ok = true;
	s_pfnProgramBinary = (PFN_ProgramBinary)VoidFnPtrLookup_GlMgr( "glProgramBinary", ok, false, NULL );
	ok = true;
	s_pfnGetProgramBinary = (PFN_GetProgramBinary)VoidFnPtrLookup_GlMgr( "glGetProgramBinary", ok, false, NULL );
	ok = true;
	s_pfnProgramParameteri = (PFN_ProgramParameteri)VoidFnPtrLookup_GlMgr( "glProgramParameteri", ok, false, NULL );
	const char *pBase = getenv( "VALVE_GAME_PATH" );
	if ( s_pfnProgramBinary && s_pfnGetProgramBinary && pBase && !getenv( "WEBOS_NO_GLCACHE" ) )
	{
		V_snprintf( s_szBinCacheDir, sizeof( s_szBinCacheDir ), "%s/glcache", pBase );
		mkdir( s_szBinCacheDir, 0755 );
	}
	printf( "WEBOS glcache: %s\n", s_szBinCacheDir[0] ? s_szBinCacheDir : "disabled" );
	if ( s_szBinCacheDir[0] )
		WebOS_PackLoad();
}

// The binaries live in a VPK: <VALVE_GAME_PATH>/glcache/glcache[_<driver tag>]_dir.vpk plus chunk files, one entry
// "p/<key>.bin" per program, all read into memory at start (one file per program is slow to open on a network share).
// New programs go to the chunk files at once (CPackedStore::AddFile); the directory is written by WebOS_PackFlushIdle
// and at exit, so a killed game only loses the entries made after the last directory write.
static std::map< uint64, std::vector< uint8 > > *s_pWebOSPack;
static CPackedStore *s_pWebOSVPK;
static std::atomic< bool > s_bWebOSVPKDirty( false );
static double s_flWebOSVPKLastAdd;
static std::mutex s_WebOSVPKMutex;			// VPK and s_pWebOSPack changes against the background directory write
static std::atomic< bool > s_bWebOSVPKWriting( false );
static void WebOS_PackEntryName( char *out, size_t n, uint64 key )
{
	V_snprintf( out, n, "p/%016llx.bin", (unsigned long long)key );
}
static void WebOS_PackAppend( uint64 key, const uint8 *p, uint32 n )
{
	if ( !s_pWebOSVPK )
		return;
	char name[64];
	WebOS_PackEntryName( name, sizeof( name ), key );
	std::lock_guard< std::mutex > lock( s_WebOSVPKMutex );
	if ( n )
		s_pWebOSVPK->AddFile( name, 0, p, n, true );
	else
		s_pWebOSVPK->RemoveFileFromDirectory( name );
	s_bWebOSVPKDirty = true;
	s_flWebOSVPKLastAdd = Plat_FloatTime();
}
void WebOS_PackFlush()
{
	std::lock_guard< std::mutex > lock( s_WebOSVPKMutex );
	if ( s_pWebOSVPK && s_bWebOSVPKDirty )
	{
		const double t0 = Plat_FloatTime();
		s_bWebOSVPKDirty = false;
		s_pWebOSVPK->Write();
		printf( "WEBOS glcache: wrote the VPK directory (%d programs) in %.0f ms\n", s_pWebOSPack ? (int)s_pWebOSPack->size() : 0, ( Plat_FloatTime() - t0 ) * 1000.0 );
	}
}
// Fallback for exits that never destroy the GL context (~GLMContext does the normal write)
static void WebOS_PackAtExit()
{
	WebOS_PackFlush();
}
// Called every Present: writes the directory on a background thread (the write is slow on a network share), 2 s after
// the last addition or every 30 s while additions keep coming.
void WebOS_PackFlushIdle()
{
	static double s_flLastFlush = 0;
	const double now = Plat_FloatTime();
	if ( !s_pWebOSVPK || !s_bWebOSVPKDirty || s_bWebOSVPKWriting || ( now - s_flWebOSVPKLastAdd < 2.0 && now - s_flLastFlush < 30.0 ) )
		return;
	s_flLastFlush = now;
	s_bWebOSVPKWriting = true;
	std::thread( []() { WebOS_PackFlush(); s_bWebOSVPKWriting = false; } ).detach();
}
static void WebOS_PackLoad()
{
	const double t0 = Plat_FloatTime();
	s_pWebOSPack = new std::map< uint64, std::vector< uint8 > >;
	if ( !g_pFullFileSystem )
	{
		printf( "WEBOS glcache: no filesystem, cache in memory only\n" );
		return;
	}
	char base[600], dirName[700];
	// One pack per Mali driver release (tag from GL_VERSION, "... v1.r46p0-..."), so a start only loads binaries its
	// driver can use. Other GL_VERSION formats share the untagged pack (the key still separates them).
	char szTag[32] = "";
	{
		const char *pVer = (const char *)gGL->glGetString( GL_VERSION );
		const char *pR = pVer ? strstr( pVer, " v1.r" ) : NULL;
		if ( pR )
		{
			pR += 4;	// "r46p0-..."
			int n = 0;
			while ( pR[n] && pR[n] != '-' && pR[n] != '.' && n < 15 ) n++;
			V_snprintf( szTag, sizeof( szTag ), "_%.*s", n, pR );
		}
	}
	V_snprintf( base, sizeof( base ), "%s/glcache%s", s_szBinCacheDir, szTag );
	s_pWebOSVPK = new CPackedStore( base, dirName, g_pFullFileSystem, true );
	s_pWebOSVPK->SetWriteChunkSize( 64 * 1024 * 1024 );
	atexit( &WebOS_PackAtExit );
	CUtlStringList names;
	s_pWebOSVPK->GetFileList( names, false, false );
	long nBytes = 0;
	for ( int i = 0; i < names.Count(); i++ )
	{
		unsigned long long k = 0;
		const char *pName = names[i];
		const char *pSlash = strrchr( pName, '/' );
		if ( sscanf( pSlash ? pSlash + 1 : pName, "%16llx", &k ) != 1 )
			continue;
		CPackedStoreFileHandle h = s_pWebOSVPK->OpenFile( pName );
		if ( !h )
			continue;
		std::vector< uint8 > &v = ( *s_pWebOSPack )[(uint64)k];
		v.resize( h.m_nFileSize );
		if ( h.m_nFileSize <= 0 || h.Read( v.data(), h.m_nFileSize ) != h.m_nFileSize )
			s_pWebOSPack->erase( (uint64)k );
		else
			nBytes += h.m_nFileSize;
	}
	if ( !s_pWebOSPack->empty() )
	{
		printf( "WEBOS glcache: %d programs from %s (%ld bytes) in %.0f ms\n", (int)s_pWebOSPack->size(), dirName, nBytes, ( Plat_FloatTime() - t0 ) * 1000.0 );
		return;
	}
	if ( szTag[0] )
	{
		// First start with a tagged pack: copy this driver's entries from the untagged pack, if there is one. They are
		// recognised by the first 12 bytes of the driver binary (magic + build), taken from a small program linked here.
		uint8 sig[16] = { 0 };
		bool bSig = false;
		{
			const char *vsrc = "#version 300 es\nvoid main(){gl_Position=vec4(0.0);}\n";
			const char *fsrc = "#version 300 es\nprecision mediump float;out vec4 o;void main(){o=vec4(1.0);}\n";
			GLuint vs = gGL->glCreateShader( GL_VERTEX_SHADER ), fs = gGL->glCreateShader( GL_FRAGMENT_SHADER );
			gGL->glShaderSource( vs, 1, &vsrc, NULL ); gGL->glCompileShader( vs );
			gGL->glShaderSource( fs, 1, &fsrc, NULL ); gGL->glCompileShader( fs );
			GLuint prog = gGL->glCreateProgram();
			gGL->glAttachShader( prog, vs ); gGL->glAttachShader( prog, fs );
			gGL->glLinkProgram( prog );
			GLint nLen = 0;
			gGL->glGetProgramiv( prog, GL_PROGRAM_BINARY_LENGTH, &nLen );
			if ( nLen >= 8 )
			{
				std::vector< uint8 > bin( nLen );
				GLenum fmt = 0;
				GLsizei nGot = 0;
				s_pfnGetProgramBinary( prog, nLen, &nGot, &fmt, bin.data() );
				if ( nGot >= 16 )
				{
					memcpy( sig, bin.data(), 16 );
					bSig = true;
					printf( "WEBOS glcache: this driver's program binary signature %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x%02x%02x%02x%02x\n",
						sig[0], sig[1], sig[2], sig[3], sig[4], sig[5], sig[6], sig[7], sig[8], sig[9], sig[10], sig[11], sig[12], sig[13], sig[14], sig[15] );
				}
			}
			gGL->glDeleteProgram( prog ); gGL->glDeleteShader( vs ); gGL->glDeleteShader( fs );
		}
		char sharedBase[600], sharedDir[700];
		V_snprintf( sharedBase, sizeof( sharedBase ), "%s/glcache", s_szBinCacheDir );
		V_snprintf( sharedDir, sizeof( sharedDir ), "%s_dir.vpk", sharedBase );
		struct stat stShared;
		if ( bSig && stat( sharedDir, &stShared ) == 0 )
		{
			CPackedStore *pShared = new CPackedStore( sharedBase, sharedDir, g_pFullFileSystem, false );
			CUtlStringList sharedNames;
			pShared->GetFileList( sharedNames, false, false );
			int nKept = 0, nOther = 0;
			for ( int i = 0; i < sharedNames.Count(); i++ )
			{
				unsigned long long k = 0;
				const char *pName = sharedNames[i];
				const char *pSlash = strrchr( pName, '/' );
				if ( sscanf( pSlash ? pSlash + 1 : pName, "%16llx", &k ) != 1 )
					continue;
				CPackedStoreFileHandle h = pShared->OpenFile( pName );
				if ( !h || h.m_nFileSize < 16 )
					continue;
				std::vector< uint8 > v( h.m_nFileSize );
				if ( h.Read( v.data(), h.m_nFileSize ) != h.m_nFileSize )
					continue;
				if ( memcmp( v.data() + 4, sig, 12 ) != 0 )	// entries are the 4-byte binary format + the driver binary (magic + build hash first)
				{
					nOther++;
					continue;
				}
				( *s_pWebOSPack )[(uint64)k].swap( v );
				nKept++;
			}
			delete pShared;
			for ( std::map< uint64, std::vector< uint8 > >::iterator it = s_pWebOSPack->begin(); it != s_pWebOSPack->end(); ++it )
				WebOS_PackAppend( it->first, it->second.data(), (uint32)it->second.size() );
			WebOS_PackFlush();
			printf( "WEBOS glcache: made %s with this driver's %d programs from the shared pack (%d of other drivers left there) in %.0f ms\n",
				dirName, nKept, nOther, ( Plat_FloatTime() - t0 ) * 1000.0 );
			return;
		}
	}
}

static uint64 WebOS_Fnv( uint64 h, const char *p, size_t n )
{
	for ( size_t i = 0; i < n; i++ )
	{
		h ^= (unsigned char)p[i];
		h *= 1099511628211ull;
	}
	return h;
}

// the alpha-test line the translator emits; the no-discard variants remove it
static const char s_szWebOSDiscard[] = "if( gl_FragData[0].a < alpha_ref ) { discard; };";
// Fragment shader objects compiled without the alpha-test discard, by program (0 = could not be made).
static std::map< CGLMProgram *, GLuint > s_WebOSNoDiscardObjs;
// Fragment shader variants with the shader-control constant baked in, by program and variant bits (made in
// FlushDrawStates, glmgr_flush.inl): bit 0 no discard, bit 1 constant 12 baked, bits 2-5 its four 0/1 components.
static std::map< std::pair< CGLMProgram *, unsigned >, GLuint > s_WebOSSpecObjs;
// does the fragment program read pc[12] at all (cached; only those get specialised variants)
bool WebOS_FragReadsPc12( CGLMProgram *fp )
{
	if ( !fp )
		return false;
	if ( fp->m_nWebOSReadsPc12 >= 0 )
		return fp->m_nWebOSReadsPc12 != 0;
	bool b = false;
	if ( fp->m_text )
	{
		const GLMShaderDesc &fd = fp->m_descs[kGLMGLSL];
		std::string t( fp->m_text + fd.m_textOffset, fd.m_textLength );
		b = t.find( "pc[12]" ) != std::string::npos;
	}
	fp->m_nWebOSReadsPc12 = b ? 1 : 0;
	return b;
}

#include "webos_fragprec.inl"
#include "webos_varypack.inl"
// The precision pass only pays off where fragment mediump floats are narrower than highp (Mali: 10 vs 23 mantissa
// bits); it is skipped where the driver reports no difference. Off with WEBOS_FRAG_PRECISION=0.
static bool WebOS_FragPrecOn()
{
	static int s_nOn = -1;
	if ( s_nOn < 0 )
	{
		const char *p = getenv( "WEBOS_FRAG_PRECISION" );
		s_nOn = ( p && !atoi( p ) ) ? 0 : 1;
		struct Args_t { void *pfn; GLint nMedium, nHigh; } args = { NULL, -1, -1 };
		bool ok = true;
		args.pfn = VoidFnPtrLookup_GlMgr( "glGetShaderPrecisionFormat", ok, false, NULL );
		if ( s_nOn && args.pfn )
		{
			struct Local
			{
				static void Run( void *pv )
				{
					Args_t *a = (Args_t *)pv;
					typedef void ( *PFN_GetShaderPrecisionFormat )( GLenum, GLenum, GLint *, GLint * );
					GLint range[2] = { 0, 0 };
					( (PFN_GetShaderPrecisionFormat)a->pfn )( GL_FRAGMENT_SHADER, 0x8DF1 /* GL_MEDIUM_FLOAT */, range, &a->nMedium );
					( (PFN_GetShaderPrecisionFormat)a->pfn )( GL_FRAGMENT_SHADER, 0x8DF2 /* GL_HIGH_FLOAT */, range, &a->nHigh );
				}
			};
			GLT_RunSync( &Local::Run, &args, "glGetShaderPrecisionFormat" );
			if ( args.nMedium > 0 && args.nHigh > 0 && args.nMedium >= args.nHigh )
				s_nOn = 0;
		}
		printf( "WEBOS fragment precision pass: %s (fragment float precision bits: mediump %d, highp %d)\n", s_nOn ? "on" : "off", args.nMedium, args.nHigh );
	}
	return s_nOn != 0;
}
static bool WebOS_VaryPackOn()
{
	static int s_nOn = -1;
	if ( s_nOn < 0 )
	{
		const char *p = getenv( "WEBOS_VARY_PACK" );
		s_nOn = ( p && !atoi( p ) ) ? 0 : 1;
		printf( "WEBOS varying packing: %s\n", s_nOn ? "on" : "off" );
	}
	return s_nOn != 0;
}
// fragment shader objects that were compiled with packed inputs (their pairs need the matching vertex variant)
static std::set< GLuint > s_WebOSPackedFragObjs;
static int s_nWebOSPrecShaders = 0, s_nWebOSPrecMedium = 0, s_nWebOSPrecHigh = 0, s_nWebOSPrecSkipped = 0, s_nWebOSPrecFailed = 0;
static int s_nWebOSPackedFrags = 0, s_nWebOSPackFailed = 0;
static GLint WebOS_CompileText( GLuint nObj, const char *pText, GLint nLen )
{
	GLint bCompiled = 0;
	gGL->glShaderSource( nObj, 1, (const GLchar **)&pText, &nLen );
	gGL->glCompileShader( nObj );
	gGL->glGetShaderiv( nObj, GL_COMPILE_STATUS, &bCompiled );
	return bCompiled;
}
// Compiles a fragment shader object from the given text, through the precision pass and the varying packing where
// they apply. Falls back step by step to the untouched text if a rewritten one does not compile.
static GLint WebOS_CompileFragment( GLuint nObj, const char *pText, GLint nLen )
{
	s_WebOSPackedFragObjs.erase( nObj );
	std::string strPrec;
	bool bPrec = false;
	WebOSFragPrec::Stats_t stats;
	if ( WebOS_FragPrecOn() )
	{
		bPrec = WebOSFragPrec::Run( pText, nLen, strPrec, stats );
		if ( !bPrec )
			s_nWebOSPrecSkipped++;
	}
	WebOSVaryPack::Layout_t lay;
	const bool bPack = WebOS_VaryPackOn() && WebOSVaryPack::ComputeLayout( pText, nLen, lay );
	for ( int nTry = 0; nTry < 2; nTry++ )
	{
		// first with the precision pass (if it applied), then without
		const bool bUsePrec = bPrec && nTry == 0;
		const char *pBase = bUsePrec ? strPrec.c_str() : pText;
		const GLint nBase = bUsePrec ? (GLint)strPrec.size() : nLen;
		if ( bPack )
		{
			std::string strPacked;
			if ( WebOSVaryPack::ApplyFS( pBase, nBase, lay, strPacked ) && WebOS_CompileText( nObj, strPacked.c_str(), (GLint)strPacked.size() ) )
			{
				s_WebOSPackedFragObjs.insert( nObj );
				s_nWebOSPackedFrags++;
				if ( bUsePrec )
				{
					s_nWebOSPrecShaders++;
					s_nWebOSPrecMedium += stats.nMedium;
					s_nWebOSPrecHigh += stats.nHigh;
				}
				if ( ( s_nWebOSPackedFrags % 25 ) == 1 )
					printf( "WEBOS varying packing: %d fragment shaders packed, %d not accepted by the compiler | precision pass: %d rewritten, %d left alone, %d failed\n",
						s_nWebOSPackedFrags, s_nWebOSPackFailed, s_nWebOSPrecShaders, s_nWebOSPrecSkipped, s_nWebOSPrecFailed );
				return GL_TRUE;
			}
			s_nWebOSPackFailed++;
			GLchar log[512];
			GLint nLog = 0;
			log[0] = 0;
			gGL->glGetShaderInfoLog( nObj, sizeof( log ), &nLog, log );
			printf( "WEBOS varying packing: packed fragment shader not usable (%s). Log: %s\n", lay.key.c_str(), log );
		}
		if ( WebOS_CompileText( nObj, pBase, nBase ) )
		{
			if ( bUsePrec )
			{
				s_nWebOSPrecShaders++;
				s_nWebOSPrecMedium += stats.nMedium;
				s_nWebOSPrecHigh += stats.nHigh;
				if ( ( s_nWebOSPrecShaders % 25 ) == 1 )
					printf( "WEBOS fragment precision pass: %d shaders rewritten (%d statements mediump, %d highp), %d left alone, %d failed to compile\n",
						s_nWebOSPrecShaders, s_nWebOSPrecMedium, s_nWebOSPrecHigh, s_nWebOSPrecSkipped, s_nWebOSPrecFailed );
			}
			return GL_TRUE;
		}
		if ( bUsePrec )
		{
			s_nWebOSPrecFailed++;
			GLchar log[1024];
			GLint nLog = 0;
			log[0] = 0;
			gGL->glGetShaderInfoLog( nObj, sizeof( log ), &nLog, log );
			printf( "WEBOS fragment precision pass: rewritten shader failed to compile, using the original. Log: %s\n", log );
		}
		else
			return GL_FALSE;
	}
	return GL_FALSE;	// not reached: the second try returns either way
}
// key bits of the pair SelectShaderPairInternal is making (built in FlushDrawStates, glmgr_flush.inl)
static bool s_bWebOSNextPairNoDiscard = false;
static unsigned s_nWebOSNextPairBits = 0;

// vertex shader objects that write the packed varyings of a given layout, per (vertex program, layout)
static std::map< std::pair< CGLMProgram *, std::string >, GLuint > s_WebOSVtxVariants;
// the vertex object attached to each pair's program (0 = none: the program came from the binary cache)
static std::map< CGLMShaderPair *, GLuint > s_WebOSPairVtxObj;
static int s_nWebOSVtxVariants = 0, s_nWebOSVtxVariantPairs = 0, s_nWebOSVtxVariantFails = 0;
static GLuint WebOS_VertexObjForLayout( CGLMProgram *vp, CGLMProgram *fp );
static GLuint WebOS_VertexObjForPair( CGLMProgram *vp, CGLMProgram *fp, GLuint nFragObj )
{
	if ( !s_WebOSPackedFragObjs.count( nFragObj ) )
		return vp->m_descs[kGLMGLSL].m_object.glsl;
	return WebOS_VertexObjForLayout( vp, fp );
}

// The vertex shader object that writes the packed varyings fp's layout reads (the base object if there is none).
// The layout comes from fp's base text: the fragment variants read the same oT components.
static GLuint WebOS_VertexObjForLayout( CGLMProgram *vp, CGLMProgram *fp )
{
	GLuint nBase = vp->m_descs[kGLMGLSL].m_object.glsl;
	const GLMShaderDesc &v = vp->m_descs[kGLMGLSL];
	const GLMShaderDesc &f = fp->m_descs[kGLMGLSL];
	WebOSVaryPack::Layout_t lay;
	if ( !vp->m_text || !fp->m_text || !WebOSVaryPack::ComputeLayout( fp->m_text + f.m_textOffset, f.m_textLength, lay ) )
	{
		printf( "WEBOS varying packing: ERROR, no layout for the packed fragment shader %s (pair with %s will not link)\n", fp->m_shaderName, vp->m_shaderName );
		return nBase;
	}
	std::pair< CGLMProgram *, std::string > key( vp, lay.key );
	std::map< std::pair< CGLMProgram *, std::string >, GLuint >::iterator it = s_WebOSVtxVariants.find( key );
	if ( it != s_WebOSVtxVariants.end() )
	{
		s_nWebOSVtxVariantPairs++;
		return it->second ? it->second : nBase;
	}
	GLuint nObj = 0;
	std::string strOut;
	if ( WebOSVaryPack::ApplyVS( vp->m_text + v.m_textOffset, v.m_textLength, lay, strOut ) )
	{
		nObj = gGL->glCreateShader( GL_VERTEX_SHADER );
		const GLchar *pSrc = strOut.c_str();
		GLint nLen = (GLint)strOut.size();
		gGL->glShaderSource( nObj, 1, &pSrc, &nLen );
		gGL->glCompileShader( nObj );
		GLint bCompiled = 0;
		gGL->glGetShaderiv( nObj, GL_COMPILE_STATUS, &bCompiled );
		if ( !bCompiled )
		{
			GLchar log[1024];
			GLint nLog = 0;
			log[0] = 0;
			gGL->glGetShaderInfoLog( nObj, sizeof( log ), &nLog, log );
			printf( "WEBOS varying packing: ERROR, variant of %s for %s failed to compile (pair will not link). Log: %s\n", vp->m_shaderName, lay.key.c_str(), log );
			gGL->glDeleteShader( nObj );
			nObj = 0;
		}
	}
	if ( !nObj )
		s_nWebOSVtxVariantFails++;
	s_WebOSVtxVariants[key] = nObj;
	s_nWebOSVtxVariants++;
	s_nWebOSVtxVariantPairs++;
	if ( ( s_nWebOSVtxVariants % 20 ) == 1 )
		printf( "WEBOS varying packing: %d vertex shader variants for %d pairs, %d failed (latest: %s, %d slots: %s)\n",
			s_nWebOSVtxVariants, s_nWebOSVtxVariantPairs, s_nWebOSVtxVariantFails, vp->m_shaderName, lay.nPacks, lay.key.c_str() );
	return nObj ? nObj : nBase;
}

static uint64 WebOS_ProgramKey( CGLMProgram *vp, CGLMProgram *fp )
{
	WebOS_BinCacheInit();
	if ( !s_szBinCacheDir[0] || !vp->m_text || !fp->m_text )
		return 0;
	static uint64 s_hDriver = 0;	// hash of the driver strings (fixed for the context)
	if ( !s_hDriver )
	{
		uint64 hd = 14695981039346656037ull;
		const char *pVer = (const char *)gGL->glGetString( GL_VERSION );
		const char *pRen = (const char *)gGL->glGetString( GL_RENDERER );
		if ( pVer ) hd = WebOS_Fnv( hd, pVer, strlen( pVer ) );
		if ( pRen ) hd = WebOS_Fnv( hd, pRen, strlen( pRen ) );
		s_hDriver = hd;
	}
	uint64 h = s_hDriver;
	const GLMShaderDesc &v = vp->m_descs[kGLMGLSL];
	const GLMShaderDesc &f = fp->m_descs[kGLMGLSL];
	h = WebOS_Fnv( h, vp->m_text + v.m_textOffset, v.m_textLength );
	h = WebOS_Fnv( h, "|", 1 );
	h = WebOS_Fnv( h, fp->m_text + f.m_textOffset, f.m_textLength );
	if ( WebOS_FragPrecOn() )
		h = WebOS_Fnv( h, "fragprec2", 9 );	// bump when webos_fragprec.inl changes what it emits
	if ( WebOS_VaryPackOn() )
		h = WebOS_Fnv( h, "varypack1", 9 );	// bump when webos_varypack.inl changes what it emits
	return h ? h : 1;
}

static bool WebOS_LoadProgramBinary( GLuint prog, uint64 key )
{
	if ( !key )
		return false;
	if ( s_pWebOSPack )
	{
		// from the in-memory pack (see WebOS_PackLoad)
		std::map< uint64, std::vector< uint8 > >::iterator it = s_pWebOSPack->find( key );
		if ( it == s_pWebOSPack->end() || it->second.size() <= sizeof( GLenum ) )
			return false;
		const uint8 *buf = it->second.data();
		GLenum fmt;
		memcpy( &fmt, buf, sizeof( fmt ) );
		{
			struct Args_t { GLuint prog; GLenum fmt; const void *p; GLsizei n; } args = { prog, fmt, buf + sizeof( fmt ), (GLsizei)( it->second.size() - sizeof( fmt ) ) };
			struct Local { static void Run( void *p ) { Args_t *a = (Args_t *)p; s_pfnProgramBinary( a->prog, a->fmt, a->p, a->n ); } };
			GLT_RunSync( &Local::Run, &args, "glProgramBinary" );
		}
		GLint linked = 0;
		gGL->glGetProgramiv( prog, GL_LINK_STATUS, &linked );
		if ( linked != GL_TRUE )
		{
			printf( "WEBOS glcache: rejected %016llx, relinking\n", (unsigned long long)key );
			{
				std::lock_guard< std::mutex > lock( s_WebOSVPKMutex );
				s_pWebOSPack->erase( it );
			}
			WebOS_PackAppend( key, NULL, 0 );
			return false;
		}
		return true;
	}
	return false;
}

static void WebOS_SaveProgramBinary( GLuint prog, uint64 key )
{
	if ( !key || !s_pWebOSPack )
		return;
	GLint len = 0;
	gGL->glGetProgramiv( prog, GL_PROGRAM_BINARY_LENGTH, &len );
	if ( len <= 0 )
		return;
	uint8 *buf = new uint8[len + sizeof( GLenum )];
	GLenum fmt = 0;
	GLsizei got = 0;
	{
		struct Args_t { GLuint prog; GLint len; GLsizei *pGot; GLenum *pFmt; void *p; } args = { prog, len, &got, &fmt, buf + sizeof( GLenum ) };
		struct Local { static void Run( void *p ) { Args_t *a = (Args_t *)p; s_pfnGetProgramBinary( a->prog, a->len, a->pGot, a->pFmt, a->p ); } };
		GLT_RunSync( &Local::Run, &args, "glGetProgramBinary" );
	}
	if ( got > 0 )
	{
		memcpy( buf, &fmt, sizeof( fmt ) );
		const uint32 n = (uint32)( got + sizeof( GLenum ) );
		{
			std::lock_guard< std::mutex > lock( s_WebOSVPKMutex );
			( *s_pWebOSPack )[key].assign( buf, buf + n );
		}
		WebOS_PackAppend( key, buf, n );
	}
	delete[] buf;
}

// WEBOS_PAIR_ONESYNC=0: make shader pairs with one GL-thread wait per GL query again (comparison)
bool WebOS_PairOneSync()
{
	static int s_nOn = -1;
	if ( s_nOn < 0 )
	{
		const char *pOpt = getenv( "WEBOS_PAIR_ONESYNC" );
		s_nOn = ( pOpt && !atoi( pOpt ) ) ? 0 : 1;
	}
	return s_nOn != 0;
}
#endif // PLATFORM_WEBOS
CON_COMMAND( gl_shader_compile_time_dump, "Dump  stats shader compile time." )
{
	ConMsg( "Shader Compile Time: %u ms (Count: %d) / Query: %u ms \n", (uint32)gShaderCompileTime.GetMilliseconds(), gShaderCompileCount, (uint32)gShaderCompileQueryTime.GetMilliseconds() );
	ConMsg( "Shader Link Time   : %u ms (Count: %d) / Query: %u ms \n", (uint32)gShaderLinkTime.GetMilliseconds(), gShaderLinkCount, (uint32)gShaderLinkQueryTime.GetMilliseconds() );
}

//===============================================================================


GLenum	GLMProgTypeToARBEnum( EGLMProgramType type )
{
	GLenum	result = 0;
	switch(type)
	{
		case	kGLMVertexProgram:		result = GL_VERTEX_PROGRAM_ARB; break;
		case	kGLMFragmentProgram:	result = GL_FRAGMENT_PROGRAM_ARB; break;
		default:	Assert( !"bad program type"); result = 0; break;
	}
	return result;
}

GLenum	GLMProgTypeToGLSLEnum( EGLMProgramType type )
{
	GLenum	result = 0;
	switch(type)
	{
		case	kGLMVertexProgram:		result = GL_VERTEX_SHADER; break;
		case	kGLMFragmentProgram:	result = GL_FRAGMENT_SHADER; break;
		default:	Assert( !"bad program type"); result = 0; break;
	}
	return result;
}

CGLMProgram::CGLMProgram( GLMContext *ctx, EGLMProgramType type )
{
	m_ctx = ctx;
	m_ctx->CheckCurrent();

	m_type		= type;
	m_nHashTag	= rand() ^ ( rand() << 15 );
	m_text		= NULL;	// no text yet
#ifdef PLATFORM_WEBOS
	m_nWebOSReadsPc12 = -1;
#endif
	
#if GLMDEBUG
	m_editable	= NULL;
#endif

	memset( &m_descs, 0, sizeof( m_descs ) );

	m_samplerMask    = 0;	// dxabstract sets this field later
	m_samplerTypes   = 0;
	m_fragDataMask   = 0;
	m_numDrawBuffers = 0;
	memset( &m_drawBuffers, 0, sizeof( m_drawBuffers ) );

	m_maxSamplers    = GLM_SAMPLER_COUNT;
	m_nNumUsedSamplers = GLM_SAMPLER_COUNT;
	m_maxVertexAttrs = kGLMVertexAttributeIndexMax;

	// create a GLSL shader object.
	GLMShaderDesc *glslDesc = &m_descs[ kGLMGLSL ];
	GLenum glslStage = GLMProgTypeToGLSLEnum( m_type );

	glslDesc->m_object.glsl = gGL->glCreateShader( glslStage );;

	m_shaderName[0] = '\0';

	m_bTranslatedProgram = false;

	m_nCentroidMask = 0;
	m_nShadowDepthSamplerMask = 0;

	m_labelName[0]	= '\0';
	m_labelIndex	= -1;
	m_labelCombo	= -1;

	// no text has arrived yet.  That's done in SetProgramText.
}

CGLMProgram::~CGLMProgram( )
{
	m_ctx->CheckCurrent();

	// if there is a GLSL shader, delete it
	GLMShaderDesc *glslDesc = &m_descs[kGLMGLSL];
	if (glslDesc->m_object.glsl)
	{
		gGL->glDeleteShader( (uint)glslDesc->m_object.glsl );	// why do I need a cast here again ?
#ifdef PLATFORM_WEBOS
		{
			s_WebOSPackedFragObjs.erase( (GLuint)glslDesc->m_object.glsl );
			std::map< CGLMProgram *, GLuint >::iterator it = s_WebOSNoDiscardObjs.find( this );
			if ( it != s_WebOSNoDiscardObjs.end() )
			{
				if ( it->second )
				{
					gGL->glDeleteShader( it->second );
					s_WebOSPackedFragObjs.erase( it->second );
				}
				s_WebOSNoDiscardObjs.erase( it );
			}
			for ( std::map< std::pair< CGLMProgram *, unsigned >, GLuint >::iterator is = s_WebOSSpecObjs.begin(); is != s_WebOSSpecObjs.end(); )
			{
				if ( is->first.first == this )
				{
					if ( is->second )
					{
						gGL->glDeleteShader( is->second );
						s_WebOSPackedFragObjs.erase( is->second );
					}
					s_WebOSSpecObjs.erase( is++ );
				}
				else
					++is;
			}
			for ( std::map< std::pair< CGLMProgram *, std::string >, GLuint >::iterator iv = s_WebOSVtxVariants.begin(); iv != s_WebOSVtxVariants.end(); )
			{
				if ( iv->first.first == this )
				{
					if ( iv->second )
						gGL->glDeleteShader( iv->second );
					s_WebOSVtxVariants.erase( iv++ );
				}
				else
					++iv;
			}
		}
#endif
		glslDesc->m_object.glsl = 0;
	}

#if GLMDEBUG
	if (m_editable)
	{
		delete m_editable;
		m_editable = NULL;
	}
#endif

	if (m_text)
	{
		free( m_text );
		m_text = NULL;
	}
	m_ctx = NULL;
}

enum EShaderSection
{
	kGLMARBVertex,		kGLMARBVertexDisabled,
	kGLMARBFragment,	kGLMARBFragmentDisabled,
	kGLMGLSLVertex,		kGLMGLSLVertexDisabled,
	kGLMGLSLFragment,	kGLMGLSLFragmentDisabled,
};

void	CGLMProgram::SetShaderName( const char *name )
{
	V_strncpy( m_shaderName, name, sizeof( m_shaderName ) );
}

void	CGLMProgram::SetProgramText( char *text )
{
	// free old text if any
	// clone new text
	// scan newtext to find sections
	// walk sections, and mark descs to indicate where text is at
	
	if (m_text)
	{
		free( m_text );
		m_text = NULL;
	}
	
	// scrub desc text references
	for( int i=0; i<kGLMNumProgramTypes; i++)
	{
		GLMShaderDesc	*desc = &m_descs[i];
		
		desc->m_textPresent = false;
		desc->m_textOffset	= 0;
		desc->m_textLength	= 0;
	}
	
	m_text = strdup( text );
	Assert( m_text != NULL );	

	#if GLMDEBUG
		// create editable text item, if it does not already exist
		if (!m_editable)
		{
			char	*suffix = "";

			switch(m_type)
			{
				case	kGLMVertexProgram:		suffix = ".vsh"; break;
				case	kGLMFragmentProgram:	suffix = ".fsh"; break;
				default:	GLMDebugger();
			}

#ifdef POSIX
            CFmtStr debugShaderPath( "%s/debugshaders/", getenv( "HOME" ) );
#else
			CFmtStr debugShaderPath( "debugshaders/" );
#endif
			_mkdir( debugShaderPath.Access() );
			m_editable = new CGLMEditableTextItem( m_text, strlen(m_text), false, debugShaderPath.Access(), suffix );
			
			// pull our string back from the editable (it has probably munged it)
			if (m_editable->HasData())
			{
				ReloadStringFromEditable();
			}
		}
	#endif

#if 0
	// scan the text and find sections
	CGLMTextSectioner		sections( m_text, strlen( m_text ), g_shaderSectionMarkers );
	
	int sectionCount = sections.Count();
	for( int i=0; i < sectionCount; i++ )
	{
		uint subtextOffset	= 0;
		uint subtextLength	= 0;
		int markerIndex		= 0;
		
		sections.GetSection( i, &subtextOffset, &subtextLength, &markerIndex );
#endif
		
	uint subtextOffset	= 0;
	uint subtextLength	= strlen( m_text );
	int markerIndex		= 0;

	// act on the section
	GLMShaderDesc *desc = NULL;
	desc = &m_descs[kGLMGLSL];
		
	// these steps are generic across both langs
	desc->m_textPresent	= true;
	desc->m_textOffset	= subtextOffset;
	desc->m_textLength	= subtextLength;
	desc->m_compiled	= false;
	desc->m_valid		= false;
		
	// find the label string
	// example:
	// trans#2871 label:vs-file vertexlit_and_unlit_generic_vs20 vs-index 294912 vs-combo 1234

	char *lineStr = strstr( m_text, "// trans#" );
	if (lineStr)
	{
		int		scratch = -1;
		
		if (this->m_type == kGLMVertexProgram)
		{
			sscanf( lineStr, "// trans#%d label:vs-file %s vs-index %d vs-combo %d", &scratch, m_labelName, &m_labelIndex, &m_labelCombo );
		}
		else
		{
			sscanf( lineStr, "// trans#%d label:ps-file %s ps-index %d ps-combo %d", &scratch, m_labelName, &m_labelIndex, &m_labelCombo );
		}
	}
}

void	CGLMProgram::CompileActiveSources	( void )
{
	// compile everything we have text for
	for( int i=0; i<kGLMNumProgramTypes; i++)
	{
		if (m_descs[i].m_textPresent)
		{
			Compile( (EGLMProgramLang)i );
		}
	}
}

void	CGLMProgram::Compile( EGLMProgramLang lang )
{
	bool bTimeShaderCompiles = (CommandLine()->FindParm( "-gl_time_shader_compiles" ) != 0);
	// If using "-gl_time_shader_compiles", keeps track of total cycle count spent on shader compiles.
	CFastTimer shaderCompileTimer;
	if (bTimeShaderCompiles)
	{
		shaderCompileTimer.Start();
	}
	
	bool noisy = false; noisy;
	int loglevel = gl_shaderpair_cachelog.GetInt();
	
	switch( lang )
	{
		case kGLMGLSL:
		{
			GLMShaderDesc *glslDesc;
			
			glslDesc = &m_descs[ kGLMGLSL ];

			GLenum glslStage = GLMProgTypeToGLSLEnum( m_type );
			glslStage;
			
			// no GLSL program either
			gGL->glUseProgram(0);
			
			// pump text into GLSL shader object

			char *section = m_text + glslDesc->m_textOffset;
			char *lastCharOfSection = section + glslDesc->m_textLength;	// actually it's one past the last textual character
			lastCharOfSection;

			#if GLMDEBUG
				if(noisy)
				{
					GLMPRINTF((">-D- CGLMProgram::Compile submitting following text for GLSL %s program (name %d) ---------------------",
						glslStage == GL_FRAGMENT_SHADER ? "fragment" : "vertex",
						glslDesc->m_object.glsl ));

					// we don't have a "print this many chars" call yet
					// just temporarily null terminate the text we want to print
					
					char saveChar = *lastCharOfSection;
					
					*lastCharOfSection= 0;
					GLMPRINTTEXT(( section, eDebugDump ));
					*lastCharOfSection= saveChar;

					GLMPRINTF(("<-D- CGLMProgram::Compile GLSL EOT--" ));
				}
			#endif

#ifdef PLATFORM_WEBOS
			double flCompileStart = Plat_FloatTime();
			GLint isCompiled = 0;
			if ( glslStage == GL_FRAGMENT_SHADER )
				isCompiled = WebOS_CompileFragment( glslDesc->m_object.glsl, section, glslDesc->m_textLength );
			else
			{
				gGL->glShaderSource( glslDesc->m_object.glsl, 1, (const GLchar **)&section, &glslDesc->m_textLength);
				gGL->glCompileShader( glslDesc->m_object.glsl );
				gGL->glGetShaderiv(glslDesc->m_object.glsl, GL_COMPILE_STATUS, &isCompiled);
			}
#else
			gGL->glShaderSource( glslDesc->m_object.glsl, 1, (const GLchar **)&section, &glslDesc->m_textLength);

			// compile
			gGL->glCompileShader( glslDesc->m_object.glsl );

			GLint isCompiled = 0;
			gGL->glGetShaderiv(glslDesc->m_object.glsl, GL_COMPILE_STATUS, &isCompiled);
#endif
#ifdef PLATFORM_WEBOS
			{
				double flMs = ( Plat_FloatTime() - flCompileStart ) * 1000.0;
				if ( flMs > 2.0 )
					printf( "SHADERCOMPILE %.1f ms at %.1f: %s\n", flMs, Plat_FloatTime(), m_shaderName );
			}
#endif

			if(isCompiled == GL_FALSE)
			{
				GLint maxLength = 0;
				gGL->glGetShaderiv(glslDesc->m_object.glsl , GL_INFO_LOG_LENGTH, &maxLength);

				GLchar  log[4096];
				gGL->glGetShaderInfoLog( glslDesc->m_object.glsl, sizeof(log), &maxLength, log );
				Msg("shader compile log: %s\n", log);
				Msg("Shader %d source is:\n===============\n%s\nn===============\n", glslDesc->m_object.glsl, section);											
			}

#if 0 //GLM_FREE_SHADER_TEXT
			// Free the shader program text - not needed anymore (GL has its own copy)
			if ( m_text && !m_descs[kGLMARB].m_textPresent )
			{
				free( m_text );
				m_text = NULL;
			}
#endif

			glslDesc->m_compiled = true;	// compiled but not necessarily valid

			// Check shader validity at creation time.  This will cause the driver to not be able to
			// multi-thread/defer shader compiles, but it is useful for getting error messages on the
			// shader when it is compiled
			bool bValidateShaderEarly = (CommandLine()->FindParm( "-gl_validate_shader_early" ) != 0);
			if (bValidateShaderEarly)
			{
				CheckValidity( lang );
			}

			if (loglevel>=2)
			{
				char tempname[128];
				//int tempindex = -1;
				//int tempcombo = -1;

				//GetLabelIndexCombo( tempname, sizeof(tempname), &tempindex, &tempcombo );
				//printf("\ncompile: - [ %s/%d/%d ] on GL name %d ", tempname, tempindex, tempcombo, glslDesc->m_object.glsl );
				

				GetComboIndexNameString( tempname, sizeof(tempname) );
				printf("\ncompile: %s on GL name %d ", tempname, glslDesc->m_object.glsl );
			}
		}
		break;
	}

	if (bTimeShaderCompiles)
	{
		shaderCompileTimer.End();
		gShaderCompileTime += shaderCompileTimer.GetDuration();
		gShaderCompileCount++;
	}
}

#if GLMDEBUG

	bool CGLMProgram::PollForChanges( void )
	{
		bool result = false;
		if (m_editable)
		{
			result = m_editable->PollForChanges();
		}
		return result;
	}

	void	CGLMProgram::ReloadStringFromEditable( void )
	{
		uint	dataSize=0;
		char	*data=NULL;
		
		m_editable->GetCurrentText( &data, &dataSize );
		
		char *buf = (char *)malloc( dataSize+1 );	// we will NULL terminate it, since the mirror copy might not be
		memcpy( buf, data, dataSize );
		buf[dataSize] = 0;
		
		SetProgramText( buf );
		
		free( buf );
	}

	bool	CGLMProgram::SyncWithEditable( void )
	{
		bool result = false;
		
		if (m_editable->PollForChanges())
		{
			ReloadStringFromEditable();

			CompileActiveSources();
			
			// invalidate shader pair cache entries using this shader..
			m_ctx->m_pairCache->PurgePairsWithShader( this );
			
			result = true;	// result true means "it changed"
		}
		return result;
	}
	
#endif


// attributes which are general to both stages
//	VP and FP:
//	
//	0x88A0         PROGRAM_INSTRUCTIONS_ARB                         VP  FP
//	0x88A1         MAX_PROGRAM_INSTRUCTIONS_ARB                     VP  FP
//	0x88A2         PROGRAM_NATIVE_INSTRUCTIONS_ARB                  VP  FP
//	0x88A3         MAX_PROGRAM_NATIVE_INSTRUCTIONS_ARB              VP  FP
//	
//	0x88A4         PROGRAM_TEMPORARIES_ARB                          VP  FP
//	0x88A5         MAX_PROGRAM_TEMPORARIES_ARB                      VP  FP
//	0x88A6         PROGRAM_NATIVE_TEMPORARIES_ARB                   VP  FP
//	0x88A7         MAX_PROGRAM_NATIVE_TEMPORARIES_ARB               VP  FP
//	
//	0x88A8         PROGRAM_PARAMETERS_ARB                           VP  FP
//	0x88A9         MAX_PROGRAM_PARAMETERS_ARB                       VP  FP
//	0x88AA         PROGRAM_NATIVE_PARAMETERS_ARB                    VP  FP
//	0x88AB         MAX_PROGRAM_NATIVE_PARAMETERS_ARB                VP  FP
//	
//	0x88AC         PROGRAM_ATTRIBS_ARB                              VP  FP
//	0x88AD         MAX_PROGRAM_ATTRIBS_ARB                          VP  FP
//	0x88AE         PROGRAM_NATIVE_ATTRIBS_ARB                       VP  FP
//	0x88AF         MAX_PROGRAM_NATIVE_ATTRIBS_ARB                   VP  FP
//	
//	0x88B4         MAX_PROGRAM_LOCAL_PARAMETERS_ARB                 VP  FP
//	0x88B5         MAX_PROGRAM_ENV_PARAMETERS_ARB                   VP  FP
//	0x88B6         PROGRAM_UNDER_NATIVE_LIMITS_ARB                  VP  FP
//
//	VP only:
//	
//	0x88B0         PROGRAM_ADDRESS_REGISTERS_ARB                    VP
//	0x88B1         MAX_PROGRAM_ADDRESS_REGISTERS_ARB                VP
//	0x88B2         PROGRAM_NATIVE_ADDRESS_REGISTERS_ARB             VP
//	0x88B3         MAX_PROGRAM_NATIVE_ADDRESS_REGISTERS_ARB         VP
//	
//	FP only:
//	
//	0x8805         PROGRAM_ALU_INSTRUCTIONS_ARB                         FP
//	0x880B         MAX_PROGRAM_ALU_INSTRUCTIONS_ARB                     FP
//	0x8808         PROGRAM_NATIVE_ALU_INSTRUCTIONS_ARB                  FP
//	0x880E         MAX_PROGRAM_NATIVE_ALU_INSTRUCTIONS_ARB              FP

//	0x8806         PROGRAM_TEX_INSTRUCTIONS_ARB                         FP
//	0x880C         MAX_PROGRAM_TEX_INSTRUCTIONS_ARB                     FP
//	0x8809         PROGRAM_NATIVE_TEX_INSTRUCTIONS_ARB                  FP
//	0x880F         MAX_PROGRAM_NATIVE_TEX_INSTRUCTIONS_ARB              FP

//	0x8807         PROGRAM_TEX_INDIRECTIONS_ARB                         FP
//	0x880D         MAX_PROGRAM_TEX_INDIRECTIONS_ARB                     FP
//	0x880A         PROGRAM_NATIVE_TEX_INDIRECTIONS_ARB                  FP
//	0x8810         MAX_PROGRAM_NATIVE_TEX_INDIRECTIONS_ARB              FP

struct GLMShaderLimitDesc
{
	GLenum	m_valueEnum;
	GLenum	m_limitEnum;
	const char	*m_debugName;
	char	m_flags;
	// m_flags - 0x01 for VP, 0x02 for FP, or set both if applicable to both
};

// macro to help make the table of what to check
#ifndef	LMD
#define	LMD( val, flags )	{ GL_PROGRAM_##val, GL_MAX_PROGRAM_##val, #val, flags }
#else
#error you need to use a different name for this macro.
#endif

GLMShaderLimitDesc	g_glmShaderLimitDescs[] = 
{
	// VP and FP..
//	LMD( INSTRUCTIONS,				3 ),
//	LMD( NATIVE_INSTRUCTIONS,		3 ),
//	LMD( NATIVE_TEMPORARIES,		3 ),
//	LMD( PARAMETERS,				3 ),
//	LMD( NATIVE_PARAMETERS,			3 ),
//	LMD( ATTRIBS,					3 ),
//	LMD( NATIVE_ATTRIBS,			3 ),

	// VP only..
//	LMD( ADDRESS_REGISTERS,			1 ),
//	LMD( NATIVE_ADDRESS_REGISTERS,	1 ),

	// FP only..
//	LMD( ALU_INSTRUCTIONS,			2 ),
//	LMD( NATIVE_ALU_INSTRUCTIONS,	2 ),
//	LMD( TEX_INSTRUCTIONS,			2 ),
//	LMD( NATIVE_TEX_INSTRUCTIONS,	2 ),
//	LMD( TEX_INDIRECTIONS,			2 ),
//	LMD( NATIVE_TEX_INDIRECTIONS,	2 ),
	
	{ 0, 0, NULL, 0 }
};

#undef LMD

bool CGLMProgram::CheckValidity( EGLMProgramLang lang )
{
	static char *targnames[] = { "vertex", "fragment" };

	bool bTimeShaderCompiles = (CommandLine()->FindParm( "-gl_time_shader_compiles" ) != 0);
	// If using "-gl_time_shader_compiles", keeps track of total cycle count spent on shader compiles.
	CFastTimer shaderCompileTimer;
	if (bTimeShaderCompiles)
	{
		shaderCompileTimer.Start();
	}

	bool bValid = false;

//#error "What the fuck?"

	switch(lang)
	{
		case kGLMGLSL:
		{
			GLMShaderDesc *glslDesc;
			glslDesc = &m_descs[ kGLMGLSL ];
			
			GLenum glslStage = GLMProgTypeToGLSLEnum( m_type ); glslStage;

			Assert( glslDesc->m_compiled );
	
			glslDesc->m_valid = true;	// assume success til we see otherwise

			// GLSL error check
			int compiled = 0;

			gGL->glGetShaderiv(glslDesc->m_object.glsl, GL_COMPILE_STATUS, &compiled);

			if (!compiled)
				glslDesc->m_valid = false;

			bValid = glslDesc->m_valid;
		}
		break;
	}

	AssertOnce( bValid );

	if (bTimeShaderCompiles)
	{
		shaderCompileTimer.End();
		gShaderCompileQueryTime += shaderCompileTimer.GetDuration();
	}

	return bValid;
}

void	CGLMProgram::LogSlow( EGLMProgramLang lang )
{
	// find the desc, see if it's marked
	GLMShaderDesc *desc = &m_descs[ lang ];

	if (!desc->m_slowMark)
	{
#if !GLM_FREE_SHADER_TEXT
		// log it
		printf(	"\n-------------- Slow %s ( CGLMProgram @ %p, lang %s, name %d ) : \n%s \n",
				m_type==kGLMVertexProgram ? "VS" : "FS",
				this,
				lang==kGLMGLSL ? "GLSL" : "ARB",
				(int)(lang==kGLMGLSL ? (int)desc->m_object.glsl : (int)desc->m_object.arb),
				m_text
		);
#endif
	}
	else	// complain on a decreasing basis (powers of two)
	{
		if ( (desc->m_slowMark & (desc->m_slowMark-1)) == 0 )
		{
			// short blurb
			printf(	"\n               Slow %s ( CGLMProgram @ %p, lang %s, name %d ) (%d times)",
					m_type==kGLMVertexProgram ? "VS" : "FS",
					this,
					lang==kGLMGLSL ? "GLSL" : "ARB",
					(int)(lang==kGLMGLSL ? (int)desc->m_object.glsl : (int)desc->m_object.arb),
					desc->m_slowMark+1
			);
		}
	}

	// mark it
	desc->m_slowMark++;
		

}

void	CGLMProgram::GetLabelIndexCombo		( char *labelOut, int labelOutMaxChars, int *indexOut, int *comboOut )
{
	// find the label string
	// example:
	// trans#2871 label:vs-file vertexlit_and_unlit_generic_vs20 vs-index 294912 vs-combo 1234
	// Done in SetProgramText
	
	*labelOut = 0;
	*indexOut = -1;

	if ((strlen( m_labelName ) != 0))
	{
		Q_strncpy( labelOut, m_labelName, labelOutMaxChars );
		*indexOut = m_labelIndex;
		*comboOut = m_labelCombo;
	}
}

void	CGLMProgram::GetComboIndexNameString	( char *stringOut, int stringOutMaxChars )		// mmmmmmmm-nnnnnnnn-filename
{
	// find the label string
	// example:
	// trans#2871 label:vs-file vertexlit_and_unlit_generic_vs20 vs-index 294912 vs-combo 1234
	// Done in SetProgramText
	
	*stringOut = 0;

	int len = strlen( m_labelName );
		
	if ( (len+20) < stringOutMaxChars )
	{
		// output formatted version
		sprintf( stringOut, "%08X-%08X-%s", m_labelCombo, m_labelIndex, m_labelName );
	}
}

//===============================================================================


CGLMShaderPair::CGLMShaderPair( GLMContext *ctx  )
{
	m_ctx = ctx;
	m_vertexProg = m_fragmentProg = NULL;

	m_program = gGL->glCreateProgram();

	m_locVertexParams = -1;
	m_locAlphaRef = -1;
	m_locVertexBoneParams = -1;
	m_locVertexScreenParams = -1;
	m_nScreenWidthHeight = 0xFFFFFFFF;
	m_locVertexInteger0 = -1;	// "i0"
	memset( m_locVertexBool, 0xFF, sizeof( m_locVertexBool ) );
	memset( m_locFragmentBool, 0xFF, sizeof( m_locFragmentBool ) );
	m_bHasBoolOrIntUniforms = false;
	
	m_locFragmentParams = -1;
	
	m_locFragmentFakeSRGBEnable = -1;
	m_fakeSRGBEnableValue = -1.0f;
	
	memset( m_locSamplers, 0xFF, sizeof( m_locSamplers ) );
	
	m_valid = false;
	m_bCheckLinkStatus = false;
	m_revision = 0;				// bumps to 1 once linked
#ifdef PLATFORM_WEBOS
	memset( m_UniformCache, 0xFF, sizeof( m_UniformCache ) );
	m_bHasFragParamsM = false;
	memset( m_UniformBufferParamsM, 0xFF, sizeof( m_UniformBufferParamsM ) );
	memset( m_UniformCacheM, 0xFF, sizeof( m_UniformCacheM ) );
#endif
}

CGLMShaderPair::~CGLMShaderPair( )
{
#ifdef PLATFORM_WEBOS
	s_WebOSPairVtxObj.erase( this );
#endif
	if (m_program)
	{
		gGL->glDeleteProgram( m_program );
		m_program = 0;
	}
}

bool CGLMShaderPair::ValidateProgramPair()
{
	if ( m_vertexProg && m_vertexProg->m_descs[kGLMGLSL].m_textPresent && !m_vertexProg->m_descs[kGLMGLSL].m_valid )
	{
		m_vertexProg->CheckValidity( kGLMGLSL );
	}
	if (m_fragmentProg && m_fragmentProg->m_descs[kGLMGLSL].m_textPresent && !m_fragmentProg->m_descs[kGLMGLSL].m_valid)
	{
		m_fragmentProg->CheckValidity( kGLMGLSL );
	}
	
	if ( !m_valid && m_bCheckLinkStatus )
	{
		bool bTimeShaderCompiles = (CommandLine()->FindParm( "-gl_time_shader_compiles" ) != 0);
		// If using "-gl_time_shader_compiles", keeps track of total cycle count spent on shader compiles.
		CFastTimer shaderCompileTimer;
		if (bTimeShaderCompiles)
		{
			shaderCompileTimer.Start();
		}

		// check for success
		GLint result = GL_TRUE;
		gGL->glGetProgramiv(m_program, GL_LINK_STATUS, &result);
		m_bCheckLinkStatus = false;

		if (result == GL_TRUE)
		{
			// success

			m_valid = true;
			m_revision++;
#ifdef PLATFORM_WEBOS
			// a (re)linked program starts with fresh uniform storage (the pcm locations are re-queried below)
			memset( m_UniformCache, 0xFF, sizeof( m_UniformCache ) );
#endif
		}
		else
		{
			GLint length = 0;
			GLint laux = 0;

			// do some digging
#if !GLM_FREE_SHADER_TEXT
			char *vtemp = strdup( m_vertexProg->m_text );
			vtemp[m_vertexProg->m_descs[kGLMGLSL].m_textOffset + m_vertexProg->m_descs[kGLMGLSL].m_textLength] = 0;

			char *ftemp = strdup( m_fragmentProg->m_text );
			ftemp[m_fragmentProg->m_descs[kGLMGLSL].m_textOffset + m_fragmentProg->m_descs[kGLMGLSL].m_textLength] = 0;

			GLMPRINTF( ("-D- ----- GLSL vertex program selected: %08x (handle %08x)", m_vertexProg, m_vertexProg->m_descs[kGLMGLSL].m_object.glsl) );
			GLMPRINTTEXT( (vtemp + m_vertexProg->m_descs[kGLMGLSL].m_textOffset, eDebugDump, GLMPRINTTEXT_NUMBEREDLINES) );

			GLMPRINTF( ("-D- ----- GLSL fragment program selected: %08x (handle %08x)", m_fragmentProg, m_fragmentProg->m_descs[kGLMGLSL].m_object.glsl) );
			GLMPRINTTEXT( (ftemp + m_fragmentProg->m_descs[kGLMGLSL].m_textOffset, eDebugDump, GLMPRINTTEXT_NUMBEREDLINES) );

			free( ftemp );
			free( vtemp );
#endif
			GLMPRINTF( ("-D- -----end-----") );
		}

		if (m_valid)
		{
			gGL->glUseProgram( m_program );

			m_ctx->NewLinkedProgram();

			m_locVertexParams = gGL->glGetUniformLocation( m_program, "vc" );
			m_locVertexBoneParams = gGL->glGetUniformLocation( m_program, "vcbones" );
			m_locVertexScreenParams = gGL->glGetUniformLocation( m_program, "vcscreen" );
			if( !gGL->m_bHave_GL_QCOM_alpha_test )
				m_locAlphaRef = gGL->glGetUniformLocation( m_program, "alpha_ref" );

			m_nScreenWidthHeight = 0xFFFFFFFF;

			m_locVertexInteger0 = gGL->glGetUniformLocation( m_program, "i0" );

			m_bHasBoolOrIntUniforms = false;
			if (m_locVertexInteger0 >= 0)
				m_bHasBoolOrIntUniforms = true;

			for (uint i = 0; i < cMaxVertexShaderBoolUniforms; i++)
			{
				char buf[256];
				V_snprintf( buf, sizeof(buf), "b%d", i );
				m_locVertexBool[i] = gGL->glGetUniformLocation( m_program, buf );
				if (m_locVertexBool[i] != -1)
					m_bHasBoolOrIntUniforms = true;
			}

			for (uint i = 0; i < cMaxFragmentShaderBoolUniforms; i++)
			{
				char buf[256];
				V_snprintf( buf, sizeof(buf), "fb%d", i );
				m_locFragmentBool[i] = gGL->glGetUniformLocation( m_program, buf );
				if (m_locFragmentBool[i] != -1)
					m_bHasBoolOrIntUniforms = true;
			}

			m_locFragmentParams = gGL->glGetUniformLocation( m_program, "pc" );
#ifdef PLATFORM_WEBOS
			m_bHasFragParamsM = false;
			memset( m_UniformBufferParamsM, 0xFF, sizeof( m_UniformBufferParamsM ) );
			memset( m_UniformCacheM, 0xFF, sizeof( m_UniformCacheM ) );
			if ( gGL->glGetUniformLocation( m_program, "pcm" ) >= 0 )
			{
				const uint nNumM = MIN( (uint)256, (uint)m_fragmentProg->m_descs[kGLMGLSL].m_highWater );
				for ( uint j = 0; j < nNumM; j++ )
				{
					char buf[32];
					V_snprintf( buf, sizeof( buf ), "pcm[%i]", j );
					m_UniformBufferParamsM[j] = gGL->glGetUniformLocation( m_program, buf );
					if ( m_UniformBufferParamsM[j] >= 0 )
						m_bHasFragParamsM = true;
				}
			}
#endif

			for (uint i = 0; i < kGLMNumProgramTypes; i++)
			{
				m_NumUniformBufferParams[i] = 0;

				if (i == kGLMVertexProgram)
				{
					if (m_locVertexParams < 0)
						continue;
				}
				else if (m_locFragmentParams < 0)
					continue;

				const uint nNum = (i == kGLMVertexProgram) ? m_vertexProg->m_descs[kGLMGLSL].m_highWater : m_fragmentProg->m_descs[kGLMGLSL].m_highWater;

				uint j;
				for (j = 0; j < nNum; j++)
				{
					char buf[256];
					V_snprintf( buf, sizeof(buf), "%cc[%i]", "vp"[i], j );
					// Grab the handle of each array element, so we can more efficiently update array elements in the middle.
#ifdef PLATFORM_WEBOS
					// Some GLES drivers (Mali) report -1 for array elements the shader never reads: record every
					// element instead of stopping at the first gap (the webOS flush code skips gaps).
					m_UniformBufferParams[i][j] = gGL->glGetUniformLocation( m_program, buf );
#else
					int l = m_UniformBufferParams[i][j] = gGL->glGetUniformLocation( m_program, buf );
					if (l < 0)
						break;
#endif
				}

				m_NumUniformBufferParams[i] = j;
			}

			m_locFragmentFakeSRGBEnable = gGL->glGetUniformLocation( m_program, "flSRGBWrite" );
			m_fakeSRGBEnableValue = -1.0f;

			for (int sampler = 0; sampler < 16; sampler++)
			{
				char tmp[16];
				sprintf( tmp, "sampler%d", sampler );	// sampler0 .. sampler1.. etc

				GLint nLoc = gGL->glGetUniformLocation( m_program, tmp );
				m_locSamplers[sampler] = nLoc;
				if (nLoc >= 0)
				{
					gGL->glUniform1i( nLoc, sampler );
				}
			}
		}
		else
		{
			m_locVertexParams = -1;
			m_locVertexBoneParams = -1;
			m_locVertexScreenParams = -1;
			m_nScreenWidthHeight = 0xFFFFFFFF;

			m_locVertexInteger0 = -1;
			memset( m_locVertexBool, 0xFF, sizeof(m_locVertexBool) );
			memset( m_locFragmentBool, 0xFF, sizeof(m_locFragmentBool) );
			m_bHasBoolOrIntUniforms = false;

			m_locFragmentParams = -1;
			m_locFragmentFakeSRGBEnable = -1;
			m_fakeSRGBEnableValue = -999;

			memset( m_locSamplers, 0xFF, sizeof(m_locSamplers) );

			m_revision = 0;
		}

		if (bTimeShaderCompiles)
		{
			shaderCompileTimer.End();
			gShaderLinkQueryTime += shaderCompileTimer.GetDuration();
		}
	}
	
	return m_valid;
}

// glUseProgram() will be called as a side effect!
bool CGLMShaderPair::SetProgramPair( CGLMProgram *vp, CGLMProgram *fp )
{
	bool bTimeShaderCompiles = (CommandLine()->FindParm( "-gl_time_shader_compiles" ) != 0);
	// If using "-gl_time_shader_compiles", keeps track of total cycle count spent on shader compiles.
	CFastTimer shaderCompileTimer;
	if (bTimeShaderCompiles)
	{
		shaderCompileTimer.Start();
	}
	
	m_valid	= false;			// assume failure
	
	// No need to check that vp and fp are valid at this point (ie shader compile succeed)
	// It is permissible to attach a shader object to a program before source code has been loaded
	// into the shader object or before the shader object has been compiled. The program won't 
	// link if one or more of the shader objects has not been successfully compiled.
	// (Defer querying the compile and link status to take advantage of GLSL shaders
	// building in parallels)
	bool vpgood = (vp != NULL);
	bool fpgood = (fp != NULL);
	
	if ( !fpgood )
	{
		// fragment side allowed to be "null".
		fp = m_ctx->m_pNullFragmentProgram;
	}

	if ( vpgood && fpgood )
	{
		if ( vp->m_nCentroidMask != fp->m_nCentroidMask )
		{
			Warning( "CGLMShaderPair::SetProgramPair: Centroid masks differ at link time of vertex shader %s and pixel shader %s!\n", 
				vp->m_shaderName, fp->m_shaderName );
		}

		// attempt link. but first, detach any previously attached programs
		if (m_vertexProg)
		{
#ifdef PLATFORM_WEBOS
			if ( s_WebOSPairVtxObj.count( this ) )
			{
				if ( s_WebOSPairVtxObj[this] )
					gGL->glDetachShader( m_program, s_WebOSPairVtxObj[this] );
			}
			else
#endif
			gGL->glDetachShader(m_program, m_vertexProg->m_descs[kGLMGLSL].m_object.glsl);
			m_vertexProg = NULL;			
		}
		
		if (m_fragmentProg)
		{
			gGL->glDetachShader(m_program, m_fragmentProg->m_descs[kGLMGLSL].m_object.glsl);
			m_fragmentProg = NULL;			
		}
		
		// now attach
		
#ifndef PLATFORM_WEBOS
		gGL->glAttachShader( m_program, vp->m_descs[kGLMGLSL].m_object.glsl );
#endif
		m_vertexProg = vp;

#ifdef PLATFORM_WEBOS
		const GLuint nBaseFragObj = fp->m_descs[kGLMGLSL].m_object.glsl;
		GLuint nFragObj = nBaseFragObj;
		bool bNoDiscard = false;
		unsigned nSpecBits = 0;
		// Compiles (or finds) the fragment variant this pair asks for and sets nFragObj / bNoDiscard / nSpecBits. Only
		// run when the linked program is not in the binary cache: a cached program needs no shader object.
		auto PrepareFragVariant = [&]()
		{
		nFragObj = nBaseFragObj; bNoDiscard = false; nSpecBits = 0;
		if ( ( s_nWebOSNextPairBits & 2 ) && fp->m_text )
		{
			// The shaders read their fog / depth-to-alpha / water-fog switches from constant 12 at run time and so
			// compute every alternative per pixel. With the constant's current (0 or 1) values written into the text,
			// the compiler drops the unused alternatives. Same values, same results.
			std::pair< CGLMProgram *, unsigned > key( fp, s_nWebOSNextPairBits );
			std::map< std::pair< CGLMProgram *, unsigned >, GLuint >::iterator it = s_WebOSSpecObjs.find( key );
			GLuint nObj = 0;
			if ( it != s_WebOSSpecObjs.end() )
				nObj = it->second;
			else
			{
				const GLMShaderDesc &fd = fp->m_descs[kGLMGLSL];
				std::string t( fp->m_text + fd.m_textOffset, fd.m_textLength );
				if ( s_nWebOSNextPairBits & 1 )
				{
					size_t n = t.find( s_szWebOSDiscard );
					if ( n != std::string::npos )
						t.replace( n, sizeof( s_szWebOSDiscard ) - 1, "" );
				}
				char szLit[64];
				snprintf( szLit, sizeof( szLit ), "vec4(%s,%s,%s,%s)", ( s_nWebOSNextPairBits & 4 ) ? "1.0" : "0.0",
					( s_nWebOSNextPairBits & 8 ) ? "1.0" : "0.0", ( s_nWebOSNextPairBits & 16 ) ? "1.0" : "0.0", ( s_nWebOSNextPairBits & 32 ) ? "1.0" : "0.0" );
				int nRepl = 0;
				for ( size_t n = t.find( "pc[12]" ); n != std::string::npos; n = t.find( "pc[12]", n + strlen( szLit ) ) )
				{
					t.replace( n, 6, szLit );
					nRepl++;
				}
				if ( nRepl )
				{
					nObj = gGL->glCreateShader( GL_FRAGMENT_SHADER );
					if ( !WebOS_CompileFragment( nObj, t.c_str(), (GLint)t.size() ) )
					{
						gGL->glDeleteShader( nObj );
						nObj = 0;
					}
				}
				s_WebOSSpecObjs[key] = nObj;
			}
			if ( nObj )
			{
				nFragObj = nObj;
				bNoDiscard = ( s_nWebOSNextPairBits & 1 ) != 0;
				nSpecBits = s_nWebOSNextPairBits;
			}
		}
		if ( !nSpecBits && s_bWebOSNextPairNoDiscard && fp->m_text )
		{
			std::map< CGLMProgram *, GLuint >::iterator it = s_WebOSNoDiscardObjs.find( fp );
			GLuint nObj = 0;
			if ( it != s_WebOSNoDiscardObjs.end() )
				nObj = it->second;
			else
			{
				const GLMShaderDesc &fd = fp->m_descs[kGLMGLSL];
				char *pCopy = (char *)malloc( fd.m_textLength + 1 );
				memcpy( pCopy, fp->m_text + fd.m_textOffset, fd.m_textLength );
				pCopy[fd.m_textLength] = 0;
				char *pHit = strstr( pCopy, s_szWebOSDiscard );
				if ( pHit )
				{
					memset( pHit, 32, sizeof( s_szWebOSDiscard ) - 1 );
					nObj = gGL->glCreateShader( GL_FRAGMENT_SHADER );
					GLint nLen = fd.m_textLength;
					GLint bCompiled = WebOS_CompileFragment( nObj, pCopy, nLen );
					if ( !bCompiled )
					{
						gGL->glDeleteShader( nObj );
						nObj = 0;
					}
				}
				free( pCopy );
				s_WebOSNoDiscardObjs[fp] = nObj;
			}
			if ( nObj )
			{
				nFragObj = nObj;
				bNoDiscard = true;
			}
		}
		};
		{
			// The variant the pair will use, decided from the shader text and earlier results without compiling anything
			// (same decisions as PrepareFragVariant: a variant whose compile failed before falls back to the base shader).
			if ( ( s_nWebOSNextPairBits & 2 ) && fp->m_text && WebOS_FragReadsPc12( fp ) )
			{
				std::map< std::pair< CGLMProgram *, unsigned >, GLuint >::iterator it = s_WebOSSpecObjs.find( std::make_pair( fp, s_nWebOSNextPairBits ) );
				if ( it == s_WebOSSpecObjs.end() || it->second )
				{
					nSpecBits = s_nWebOSNextPairBits;
					bNoDiscard = ( s_nWebOSNextPairBits & 1 ) != 0;
				}
			}
			if ( !nSpecBits && s_bWebOSNextPairNoDiscard && fp->m_text )
			{
				std::map< CGLMProgram *, GLuint >::iterator it = s_WebOSNoDiscardObjs.find( fp );
				if ( it != s_WebOSNoDiscardObjs.end() )
					bNoDiscard = it->second != 0;
				else
				{
					const GLMShaderDesc &fd = fp->m_descs[kGLMGLSL];
					bNoDiscard = std::string( fp->m_text + fd.m_textOffset, fd.m_textLength ).find( s_szWebOSDiscard ) != std::string::npos;
				}
			}
		}
		gGL->glAttachShader( m_program, nFragObj );
		s_WebOSPairVtxObj[this] = 0;	// the vertex object is only made and attached if the program has to be linked (see below)
#else
		gGL->glAttachShader( m_program, fp->m_descs[kGLMGLSL].m_object.glsl );
#endif
		m_fragmentProg = fp;
	
		// force the locations for input attributes v0-vN to be at locations 0-N
		// use the vertex attrib map to know which slots are live or not... oy!  we don't have that map yet... but it's OK.
		// fallback - just force v0-v15 to land in locations 0-15 as a standard.
		
		for( int i = 0; i < 16; i++ )
		{
			char tmp[16];
			sprintf(tmp, "v%d", i);	// v0 v1 v2 ... et al
				
			gGL->glBindAttribLocation( m_program, i, tmp );
		}
#if !GLM_FREE_SHADER_TEXT
		if (CommandLine()->CheckParm("-dumpallshaders"))
		{
			// Dump all shaders, for debugging.
			FILE* pFile = fopen("shaderdump.txt", "a+");
			if (pFile)
			{
				fprintf(pFile, "--------------VP:%s\n%s\n", vp->m_shaderName, vp->m_text);
				fprintf(pFile, "--------------FP:%s\n%s\n", fp->m_shaderName, fp->m_text);
				fclose(pFile);
			}
		}
#endif

		// now link
#ifdef PLATFORM_WEBOS
		// Mali compiles at link time (50-300 ms per pair): keep the linked program binaries on disk and reload them
		// with glProgramBinary on later runs.
		double flLinkStart = Plat_FloatTime();
		GLint isLinked = 0;
		uint64 nBinKey = WebOS_ProgramKey( vp, fp );
		const uint64 nBaseBinKey = nBinKey;
		auto VariantKey = [&]() -> uint64
		{
			uint64 k = nBaseBinKey;
			if ( k && nSpecBits )
				k ^= 0xC2B2AE3D27D4EB4Full * ( nSpecBits | 0x100u );	// specialised variant: a different program per bit set
			else if ( k && bNoDiscard )
				k ^= 0x9E3779B97F4A7C15ull;	// the variant without the alpha-test discard is a different program
			return k;
		};
		nBinKey = VariantKey();
		bool bFromCache = WebOS_LoadProgramBinary( m_program, nBinKey );
		if ( !bFromCache && ( nSpecBits || bNoDiscard ) )
		{
			// not cached: now build the variant, put it in place of the base shader, and key the program by what was built
			PrepareFragVariant();
			if ( nFragObj != nBaseFragObj )
			{
				gGL->glDetachShader( m_program, nBaseFragObj );
				gGL->glAttachShader( m_program, nFragObj );
			}
			nBinKey = VariantKey();
		}
		if ( bFromCache )
		{
			isLinked = GL_TRUE;
		}
		else
		{
			if ( s_pfnProgramParameteri )
			{
				GLuint nProg = m_program;
				struct Local { static void Run( void *p ) { s_pfnProgramParameteri( *(GLuint *)p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE ); } };
				GLT_RunSync( &Local::Run, &nProg, "glProgramParameteri" );
			}
			{
				// not in the binary cache: only now compile (or look up) the vertex shader variant this pair needs
				GLuint nVtxObj = WebOS_VertexObjForPair( vp, fp, nFragObj );
				s_WebOSPairVtxObj[this] = nVtxObj;
				gGL->glAttachShader( m_program, nVtxObj );
			}
			gGL->glLinkProgram( m_program );
			gGL->glGetProgramiv(m_program, GL_LINK_STATUS, &isLinked);
			if ( isLinked == GL_TRUE )
				WebOS_SaveProgramBinary( m_program, nBinKey );
		}
		{
			double flMs = ( Plat_FloatTime() - flLinkStart ) * 1000.0;
			WebOS_HitchAdd( WEBOS_HITCH_LINKS, 1 );
			WebOS_HitchAdd( WEBOS_HITCH_LINK_US, (int)( flMs * 1000.0 ) );
			if ( flMs > 2.0 )
			{
				char szV[128] = "", szF[128] = "";
				vp->GetComboIndexNameString( szV, sizeof( szV ) );
				fp->GetComboIndexNameString( szF, sizeof( szF ) );
				printf( "SHADERLINK %.1f ms at %.1f%s: %s + %s [%s | %s | bits %u]\n", flMs, Plat_FloatTime(), bFromCache ? " (cached)" : "", vp->m_shaderName, fp->m_shaderName,
					szV, szF, s_nWebOSNextPairBits );
			}
		}
#else
		gGL->glLinkProgram( m_program );

		GLint isLinked = 0;
		gGL->glGetProgramiv(m_program, GL_LINK_STATUS, &isLinked);
#endif
		if(isLinked == GL_FALSE)
		{
			GLint maxLength = 0;
			gGL->glGetShaderiv(m_program, GL_INFO_LOG_LENGTH, &maxLength);

			GLchar  log[4096];
			gGL->glGetProgramInfoLog( m_program, sizeof(log), &maxLength, log );
			if( maxLength )
			{
				Msg("vp: \n%s\nfp: \n%s\n", vp->m_text, fp->m_text );
				Msg("shader %d link log: %s\n", m_program, log);
			}
		}
		
		m_bCheckLinkStatus = true;
	}
	else
	{
		// fail
		Assert(!"Can't link these programs");
	}

	// Check shader validity at creation time.  This will cause the driver to not be able to
	// multi-thread/defer shader compiles, but it is useful for getting error messages on the
	// shader when it is compiled
	bool bValidateShaderEarly = (CommandLine()->FindParm( "-gl_validate_shader_early" ) != 0);
	if (bValidateShaderEarly)
	{
		ValidateProgramPair();
	}

	if (bTimeShaderCompiles)
	{
		shaderCompileTimer.End();
		gShaderLinkTime += shaderCompileTimer.GetDuration();
		gShaderLinkCount++;
	}

	return m_valid;
}


bool	CGLMShaderPair::RefreshProgramPair		( void )
{
	// re-link and re-query the uniforms.
	
	// since SetProgramPair knows how to detach previously attached shader objects, just pass the same ones in again.
	CGLMProgram	*vp = m_vertexProg;
	CGLMProgram	*fp = m_fragmentProg;
	
	bool vpgood = (vp!=NULL) && (vp->m_descs[ kGLMGLSL ].m_valid);
	bool fpgood = (fp!=NULL) && (fp->m_descs[ kGLMGLSL ].m_valid);

	if (vpgood && fpgood)
	{
		SetProgramPair( vp, fp );
	}
	else
	{
		DebuggerBreak();
		return false;
	}
	
	return false;
}


//===============================================================================

CGLMShaderPairCache::CGLMShaderPairCache( GLMContext *ctx  )
{
	m_ctx = ctx;
	
	m_mark = 1;
	
	m_rowsLg2 = gl_shaderpair_cacherows_lg2.GetInt();
	if (m_rowsLg2 < 10)
			m_rowsLg2 = 10;
	m_rows = 1<<m_rowsLg2;
	m_rowsMask = m_rows - 1;

	m_waysLg2 = gl_shaderpair_cacheways_lg2.GetInt();
	if (m_waysLg2 < 5)
		m_waysLg2 = 5;
	m_ways = 1<<m_waysLg2;

	m_entryCount = m_rows * m_ways;
	
	uint entryTableSize = m_rows * m_ways * sizeof(CGLMPairCacheEntry);
	m_entries = (CGLMPairCacheEntry*)malloc( entryTableSize );				// array[ m_rows ][ m_ways ]
	memset( m_entries, 0, entryTableSize );
	
	uint evictTableSize = m_rows * sizeof(uint);
	m_evictions = (uint*)malloc( evictTableSize );
	memset (m_evictions, 0, evictTableSize);

#if GL_SHADER_PAIR_CACHE_STATS
	// hit counter table is same size
	m_hits = (uint*)malloc( evictTableSize );
	memset (m_hits, 0, evictTableSize);
#endif
}

CGLMShaderPairCache::~CGLMShaderPairCache( )
{
	if (gl_shaderpair_cachelog.GetInt())
	{
		DumpStats();
	}

	// free all the built pairs
	// free the entry table
	bool purgeResult = this->Purge();
	(void)purgeResult;
	Assert( !purgeResult );
	
	if (m_entries)
	{
		free( m_entries );
		m_entries = NULL;
	}

	if (m_evictions)
	{
		free( m_evictions );
		m_evictions = NULL;
	}

#if GL_SHADER_PAIR_CACHE_STATS
	if (m_hits)
	{
		free( m_hits );
		m_hits = NULL;
	}
#endif
}

// Set this convar internally to build or add to the shader pair cache file (link hints)
// We really only expect this to work on POSIX
static ConVar glm_cacheprograms( "glm_cacheprograms", "0", FCVAR_DEVELOPMENTONLY );

#define PROGRAM_CACHE_FILE "program_cache.cfg"

static void WriteToProgramCache( CGLMShaderPair *pair )
{
	KeyValues *pProgramCache = new KeyValues( "programcache" );
	pProgramCache->LoadFromFile( g_pFullFileSystem, PROGRAM_CACHE_FILE, "MOD" );

	if ( !pProgramCache )
	{
		Warning( "Could not write to program cache file!\n" );
		return;
	}

	// extract values of interest which represent a pair of shaders
	
	char	vprogramName[128];
	int		vprogramStaticIndex = -1;
	int		vprogramDynamicIndex = -1;
	pair->m_vertexProg->GetLabelIndexCombo( vprogramName, sizeof(vprogramName), &vprogramStaticIndex, &vprogramDynamicIndex );

	
	char	pprogramName[128];
	int		pprogramStaticIndex = -1;
	int		pprogramDynamicIndex = -1;
	pair->m_fragmentProg->GetLabelIndexCombo( pprogramName, sizeof(pprogramName), &pprogramStaticIndex, &pprogramDynamicIndex );

	// make up a key - this thing is really a list of tuples, so need not be keyed by anything particular
	KeyValues *pProgramKey = pProgramCache->CreateNewKey();
	Assert( pProgramKey );

	pProgramKey->SetString	( "vs", vprogramName );
	pProgramKey->SetString	( "ps", pprogramName );

	pProgramKey->SetInt		( "vs_static", vprogramStaticIndex );
	pProgramKey->SetInt		( "ps_static", pprogramStaticIndex );

	pProgramKey->SetInt		( "vs_dynamic", vprogramDynamicIndex );
	pProgramKey->SetInt		( "ps_dynamic", pprogramDynamicIndex );

	pProgramCache->SaveToFile( g_pFullFileSystem, PROGRAM_CACHE_FILE, "MOD" );
	pProgramCache->deleteThis();
}

// Calls glUseProgram() as a side effect
CGLMShaderPair	*CGLMShaderPairCache::SelectShaderPairInternal( CGLMProgram *vp, CGLMProgram *fp, uint extraKeyBits, int rowIndex )
{
	CGLMShaderPair	*result = NULL;
		
#if GLMDEBUG
	int loglevel = gl_shaderpair_cachelog.GetInt();
#else
	const int loglevel = 0;
#endif

	char vtempname[128];
	int vtempindex = -1; vtempindex;
	int vtempcombo = -1; vtempcombo;

	char ptempname[128];
	int ptempindex = -1; ptempindex;
	int ptempcombo = -1; ptempcombo;
	
	CGLMPairCacheEntry *row = HashRowPtr( rowIndex );
	
	// Re-probe to find the oldest and first unoccupied entry (this func should be very rarely called if the cache is properly configured so re-scanning shouldn't matter).
	int hitway, emptyway, oldestway;
	HashRowProbe( row, vp, fp, extraKeyBits, hitway, emptyway, oldestway );
	Assert( hitway == -1 );

	// we missed.  if there is no empty way, then somebody's getting evicted.
	int destway = -1;
		
	if (emptyway>=0)
	{			
		destway = emptyway;

		if (loglevel >= 2)  // misses logged at level 3 and higher
		{
			printf("\nSSP: miss - row %05d - ", rowIndex );
		}
	}
	else
	{
		// evict the oldest way
		Assert( oldestway >= 0);	// better not come back negative
			
		CGLMPairCacheEntry *evict = row + oldestway;
			
		Assert( evict->m_pair != NULL );
		Assert( evict->m_pair != m_ctx->m_pBoundPair );	// just check
			
		///////////////////////FIXME may need to do a shoot-down if the pair being evicted is currently active in the context
			
		m_evictions[ rowIndex ]++;

		// log eviction if desired
		if (loglevel >= 2)  // misses logged at level 3 and higher
		{
			//evict->m_vertexProg->GetLabelIndexCombo( vtempname, sizeof(vtempname), &vtempindex, &vtempcombo );
			//evict->m_fragmentProg->GetLabelIndexCombo( ptempname, sizeof(ptempname), &ptempindex, &ptempcombo );
			//printf("\nSSP: miss - row %05d - [ %s/%d/%d %s/%d/%d ]'s %d'th eviction - ", rowIndex, vtempname, vtempindex, vtempcombo, ptempname, ptempindex, ptempcombo, m_evictions[ rowIndex ] );

			evict->m_vertexProg->GetComboIndexNameString( vtempname, sizeof(vtempname) );
			evict->m_fragmentProg->GetComboIndexNameString( ptempname, sizeof(ptempname) );				
			printf("\nSSP: miss - row %05d - [ %s + %s ]'s %d'th eviction - ", rowIndex, vtempname, ptempname, m_evictions[ rowIndex ] );
		}

		delete evict->m_pair;	evict->m_pair = NULL;
		memset( evict, 0, sizeof(*evict) );
			
		destway = oldestway;
	}

	// make the new entry
	CGLMPairCacheEntry *newentry = row + destway;
		
	newentry->m_lastMark = m_mark;
	newentry->m_vertexProg = vp;
	newentry->m_fragmentProg = fp;
	newentry->m_extraKeyBits = extraKeyBits;
	newentry->m_pair = new CGLMShaderPair( m_ctx );
	Assert( newentry->m_pair );
#ifdef PLATFORM_WEBOS
	s_bWebOSNextPairNoDiscard = ( extraKeyBits & 1 ) != 0;
	s_nWebOSNextPairBits = extraKeyBits;
	const double flPairStart = Plat_FloatTime();
	struct PairTime_t { double t0; ~PairTime_t() { WebOS_HitchAdd( WEBOS_HITCH_PAIR_US, (int)( ( Plat_FloatTime() - t0 ) * 1e6 ) ); } } pairTime = { flPairStart };
	if ( WebOS_PairOneSync() )
	{
		// One job on the GL thread instead of hundreds of waits: every value-returning GL call made from the render
		// thread first waits for the GL thread to drain its queue. Same calls, same order.
		struct Args_t { CGLMShaderPair *pPair; CGLMProgram *vp, *fp; } args = { newentry->m_pair, vp, fp };
		struct Local { static void Run( void *p ) { Args_t *a = (Args_t *)p; a->pPair->SetProgramPair( a->vp, a->fp ); } };
		GLT_RunSync( &Local::Run, &args, "SetProgramPair" );
	}
	else
		newentry->m_pair->SetProgramPair( vp, fp );
	s_bWebOSNextPairNoDiscard = false;
	s_nWebOSNextPairBits = 0;
	if ( g_nWebOSWarmDone )
	{
		// the material warm-up should have made every pair play needs: this one it missed
		static int s_nWarmMisses = 0;
		if ( ++s_nWarmMisses <= 60 )
		{
			char szV[160], szF[160];
			vp->GetComboIndexNameString( szV, sizeof( szV ) );
			fp->GetComboIndexNameString( szF, sizeof( szF ) );
			printf( "WARM miss %d at %.2f: %s + %s bits %u, material %s\n", s_nWarmMisses, Plat_FloatTime(), szV, szF, extraKeyBits,
				g_pWebOSBoundMaterial ? g_pWebOSBoundMaterial : "?" );
		}
	}
#else
	newentry->m_pair->SetProgramPair( vp, fp );
#endif

	if (loglevel >= 2)  // say a little bit more
	{
		//newentry->m_vertexProg->GetLabelIndexCombo( vtempname, sizeof(vtempname), &vtempindex, &vtempcombo );
		//newentry->m_fragmentProg->GetLabelIndexCombo( ptempname, sizeof(ptempname), &ptempindex, &ptempcombo );			
		//printf("new [ %s/%d/%d %s/%d/%d ]", vtempname, vtempindex, vtempcombo, ptempname, ptempindex, ptempcombo );

		newentry->m_vertexProg->GetComboIndexNameString( vtempname, sizeof(vtempname) );
		newentry->m_fragmentProg->GetComboIndexNameString( ptempname, sizeof(ptempname) );				
		printf("new [ %s + %s ]", vtempname, ptempname );
	}

	m_mark = m_mark+1;
	if (!m_mark)		// somewhat unlikely this will ever be reached.. but we need to avoid zero as a mark value
	{
		m_mark = 1;
	}

	result = newentry->m_pair;

	if (glm_cacheprograms.GetInt())
	{
		WriteToProgramCache( newentry->m_pair );
	}
		
	return result;
}

void	CGLMShaderPairCache::QueryShaderPair( int index, GLMShaderPairInfo *infoOut )
{
	if ( (index<0) || ( static_cast<uint>(index) >= (m_rows*m_ways) ) )
	{
		// no such location
		memset( infoOut, 0, sizeof(*infoOut) );
		
		infoOut->m_status = -1;
	}
	else
	{
		// locate the entry, and see if an active pair is present.
		// if so, extract info and return with m_status=1.
		// if not, exit with m_status = 0.

		CGLMPairCacheEntry *entry = &m_entries[index];
		
		if (entry->m_pair)
		{
			// live
			// extract values of interest for caller

			entry->m_pair->m_vertexProg->GetLabelIndexCombo		( infoOut->m_vsName, sizeof(infoOut->m_vsName), &infoOut->m_vsStaticIndex, &infoOut->m_vsDynamicIndex );
			entry->m_pair->m_fragmentProg->GetLabelIndexCombo	( infoOut->m_psName, sizeof(infoOut->m_psName), &infoOut->m_psStaticIndex, &infoOut->m_psDynamicIndex );

			infoOut->m_status = 1;
		}
		else
		{
			// not
			memset( infoOut, 0, sizeof(*infoOut) );
			infoOut->m_status = 0;
		}
	}
}

bool CGLMShaderPairCache::PurgePairsWithShader( CGLMProgram *prog )
{
	bool result = false;
	
	// walk all rows*ways
	int limit = m_rows * m_ways;
	for( int i=0; i < limit; i++)
	{
		CGLMPairCacheEntry *entry = &m_entries[i];
		
		if (entry->m_pair)
		{
			//scrub it, if not currently bound, and if the supplied shader matches either stage
			if ( (entry->m_vertexProg==prog) || (entry->m_fragmentProg==prog) )
			{
				// found it, but does it conflict with bound pair ?
				if (entry->m_pair == m_ctx->m_pBoundPair)
				{
					m_ctx->m_pBoundPair = NULL;
					m_ctx->m_bDirtyPrograms = true;
				}
				delete entry->m_pair;
				memset( entry, 0, sizeof(*entry) );
			}
		}
	}
	return result;
}

bool CGLMShaderPairCache::Purge( void )
{
	bool result = false;
	
	// walk all rows*ways
	int limit = m_rows * m_ways;
	for( int i=0; i < limit; i++)
	{
		CGLMPairCacheEntry *entry = &m_entries[i];
		
		if (entry->m_pair)
		{
			//scrub it, unless the pair is the currently bound pair in our parent glm context
			if (entry->m_pair != m_ctx->m_pBoundPair)
			{
				delete entry->m_pair;
				memset( entry, 0, sizeof(*entry) );
			}
			else
			{
				result = true;
			}
		}
	}
	return result;
}
	
void			CGLMShaderPairCache::DumpStats			( void )
{
#if GL_SHADER_PAIR_CACHE_STATS
	printf("\n------------------\npair cache stats");
	int total = 0;
	for( uint row=0; row < m_rows; row++ )
	{
		if ( (m_evictions[row] != 0) || (m_hits[row] != 0) )
		{
			printf("\n row %d : %d evictions, %d hits",row,m_evictions[row], m_hits[row]);
			total += m_evictions[row];
		}
	}
	printf("\n\npair cache evictions: %d\n-----------------------\n",total );
#endif
}
	
	//===============================



#ifdef PLATFORM_WEBOS
//-----------------------------------------------------------------------------
// webOS diagnostic: if /tmp/matdump holds a material name substring, the GLSL of every shader pair drawn with a
// matching material is appended once to /tmp/matdump.txt (with the material name and key bits). The file is polled
// every 4096 calls.
//-----------------------------------------------------------------------------
void WebOS_MatDump( CGLMProgram *vp, CGLMProgram *fp, uint nKeyBits )
{
	static int s_nPoll = 0;
	static char s_szMatch[64] = "";
	if ( ( ++s_nPoll & 4095 ) == 0 )
	{
		s_szMatch[0] = 0;
		FILE *f = fopen( "/tmp/matdump", "r" );
		if ( f )
		{
			if ( fscanf( f, "%63s", s_szMatch ) != 1 )
				s_szMatch[0] = 0;
			fclose( f );
		}
	}
	if ( !s_szMatch[0] || !vp || !fp || !g_pWebOSBoundMaterial || !V_stristr( g_pWebOSBoundMaterial, s_szMatch ) )
		return;
	static CUtlVector< uint64 > s_Done;
	const uint64 key = ( (uint64)(uintptr_t)vp << 32 ) ^ (uint64)(uintptr_t)fp ^ ( (uint64)nKeyBits << 56 );
	if ( s_Done.Find( key ) >= 0 || s_Done.Count() > 200 )
		return;
	s_Done.AddToTail( key );
	FILE *fDump = fopen( "/tmp/matdump.txt", "a" );
	if ( !fDump )
		return;
	fprintf( fDump, "=====PAIR material=%s vs=%s ps=%s keybits=%u\n--VS\n", g_pWebOSBoundMaterial, vp->m_shaderName, fp->m_shaderName, nKeyBits );
	if ( vp->m_text )
		fwrite( vp->m_text + vp->m_descs[kGLMGLSL].m_textOffset, 1, vp->m_descs[kGLMGLSL].m_textLength, fDump );
	fprintf( fDump, "\n--FS\n" );
	if ( fp->m_text )
		fwrite( fp->m_text + fp->m_descs[kGLMGLSL].m_textOffset, 1, fp->m_descs[kGLMGLSL].m_textLength, fDump );
	fputc( '\n', fDump );
	fclose( fDump );
}
#endif
