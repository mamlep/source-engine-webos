//========= webOS port ========================================================//
//
// Purpose: builds the webOS launcher splash picture from the game's own textures on the device, so the app package
// ships no image made from the game files. The picture is the game's startup graphic (engine/sys_getmodes.cpp
// DrawStartupGraphic): console/<background>_widescreen.vtf stretched to 1920x1080, with console/startup_loading.vtf
// x1.5 (the game draws it at its own size on a 1280x720 screen) alpha-blended into the bottom-right corner.
// Self-contained (VTF + DXT decode, bilinear scale, PNG encode with zlib) and engine-free, so it runs on a worker
// thread. Only engine/cl_main.cpp (PLATFORM_WEBOS) includes it.
//
//=============================================================================//
#ifndef WEBOS_SPLASHGEN_H
#define WEBOS_SPLASHGEN_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "zlib/zlib.h"

namespace WebOSSplash
{

// RGBA8 image (straight alpha), malloc'd pixels
struct Image_t
{
	int w, h;
	uint8_t *p;
};

static inline uint32_t RdU32( const uint8_t *p ) { return p[0] | ( p[1] << 8 ) | ( p[2] << 16 ) | ( (uint32_t)p[3] << 24 ); }
static inline int RdU16( const uint8_t *p ) { return p[0] | ( p[1] << 8 ); }

static inline void Rgb565( int c, uint8_t *o )
{
	const int r = ( c >> 11 ) & 31, g = ( c >> 5 ) & 63, b = c & 31;
	o[0] = (uint8_t)( ( r << 3 ) | ( r >> 2 ) );
	o[1] = (uint8_t)( ( g << 2 ) | ( g >> 4 ) );
	o[2] = (uint8_t)( ( b << 3 ) | ( b >> 2 ) );
	o[3] = 255;
}

// DXT colour block -> 16 RGBA texels; bFourColour: DXT3/5 always use the 4-colour mode
static void DecodeColourBlock( const uint8_t *b, bool bFourColour, uint8_t out[16][4] )
{
	const int c0 = RdU16( b ), c1 = RdU16( b + 2 );
	uint8_t pal[4][4];
	Rgb565( c0, pal[0] );
	Rgb565( c1, pal[1] );
	for ( int i = 0; i < 3; i++ )
	{
		if ( c0 > c1 || bFourColour )
		{
			pal[2][i] = (uint8_t)( ( 2 * pal[0][i] + pal[1][i] + 1 ) / 3 );
			pal[3][i] = (uint8_t)( ( pal[0][i] + 2 * pal[1][i] + 1 ) / 3 );
		}
		else
		{
			pal[2][i] = (uint8_t)( ( pal[0][i] + pal[1][i] ) / 2 );
			pal[3][i] = 0;
		}
	}
	pal[2][3] = 255;
	pal[3][3] = ( c0 > c1 || bFourColour ) ? 255 : 0;
	const uint32_t idx = RdU32( b + 4 );
	for ( int t = 0; t < 16; t++ )
		memcpy( out[t], pal[( idx >> ( 2 * t ) ) & 3], 4 );
}

// image format numbers as in public/bitmap/imageformat.h
enum
{
	FMT_RGBA8888 = 0, FMT_ABGR8888 = 1, FMT_RGB888 = 2, FMT_BGR888 = 3, FMT_ARGB8888 = 11, FMT_BGRA8888 = 12,
	FMT_DXT1 = 13, FMT_DXT3 = 14, FMT_DXT5 = 15, FMT_BGRX8888 = 16, FMT_DXT1_ONEBITALPHA = 20,
};

static int BlockBytes( int fmt )	// DXT: bytes per 4x4 block, else -(bytes per texel); 0 = unsupported
{
	switch ( fmt )
	{
	case FMT_DXT1: case FMT_DXT1_ONEBITALPHA: return 8;
	case FMT_DXT3: case FMT_DXT5: return 16;
	case FMT_RGB888: case FMT_BGR888: return -3;
	case FMT_RGBA8888: case FMT_ABGR8888: case FMT_ARGB8888: case FMT_BGRA8888: case FMT_BGRX8888: return -4;
	}
	return 0;
}

static size_t MipBytes( int fmt, int w, int h )
{
	const int b = BlockBytes( fmt );
	if ( b > 0 )
		return (size_t)( ( w + 3 ) / 4 ) * ( ( h + 3 ) / 4 ) * b;
	return (size_t)w * h * -b;
}

// largest mip of frame 0 of a 2D VTF (7.0-7.5) -> RGBA8. Returns an error string, or NULL on success.
static const char *DecodeVTF( const uint8_t *d, size_t n, Image_t *pOut )
{
	pOut->p = NULL;
	if ( n < 65 || memcmp( d, "VTF", 4 ) != 0 )
		return "not a VTF";
	const uint32_t nMajor = RdU32( d + 4 ), nMinor = RdU32( d + 8 ), nHeader = RdU32( d + 12 );
	if ( nMajor != 7 || nMinor > 5 )
		return "unsupported VTF version";
	const int w = RdU16( d + 16 ), h = RdU16( d + 18 );
	const uint32_t nFlags = RdU32( d + 20 );
	const int nFrames = RdU16( d + 24 );
	const int fmt = (int)RdU32( d + 52 ), nMips = d[56], lowFmt = (int)RdU32( d + 57 ), lw = d[61], lh = d[62];
	const int nDepth = nMinor >= 2 ? RdU16( d + 63 ) : 1;
	if ( w <= 0 || h <= 0 || w > 4096 || h > 4096 || nMips < 1 || nFrames < 1 || nDepth > 1 || ( nFlags & 0x4000 ) /* envmap */ )
		return "unsupported VTF layout";
	if ( !BlockBytes( fmt ) )
		return "unsupported VTF format";
	uint64_t nOfs = 0;
	if ( nMinor >= 3 )
	{
		if ( n < 80 )
			return "truncated VTF";
		const uint32_t nRes = RdU32( d + 68 );
		for ( uint32_t i = 0; i < nRes && 80 + 8 * ( i + 1 ) <= n; i++ )
		{
			const uint8_t *r = d + 80 + 8 * i;
			if ( r[0] == 0x30 && r[1] == 0 && r[2] == 0 )	// high-res image data
				nOfs = RdU32( r + 4 );
		}
		if ( !nOfs )
			return "no VTF image data";
	}
	else
	{
		nOfs = nHeader;
		if ( lowFmt != -1 && lw && lh )
		{
			if ( !BlockBytes( lowFmt ) )
				return "unsupported VTF format";
			nOfs += MipBytes( lowFmt, lw, lh );
		}
	}
	for ( int m = nMips - 1; m >= 1; m-- )	// mips are stored smallest first, each with all frames
	{
		const int mw = w >> m ? w >> m : 1, mh = h >> m ? h >> m : 1;
		nOfs += (uint64_t)MipBytes( fmt, mw, mh ) * nFrames;
	}
	if ( nOfs + MipBytes( fmt, w, h ) > n )
		return "truncated VTF";
	const uint8_t *s = d + (size_t)nOfs;
	uint8_t *o = (uint8_t *)malloc( (size_t)w * h * 4 );
	if ( !o )
		return "out of memory";
	const int bb = BlockBytes( fmt );
	if ( bb > 0 )
	{
		for ( int by = 0; by < h; by += 4 )
			for ( int bx = 0; bx < w; bx += 4, s += bb )
			{
				uint8_t tex[16][4];
				const uint8_t *pColour = bb == 16 ? s + 8 : s;
				DecodeColourBlock( pColour, bb == 16, tex );
				if ( fmt == FMT_DXT3 )
				{
					for ( int t = 0; t < 16; t++ )
						tex[t][3] = (uint8_t)( ( ( s[t / 2] >> ( 4 * ( t & 1 ) ) ) & 15 ) * 17 );
				}
				else if ( fmt == FMT_DXT5 )
				{
					int a[8];
					a[0] = s[0];
					a[1] = s[1];
					if ( a[0] > a[1] )
						for ( int i = 1; i < 7; i++ )
							a[i + 1] = ( ( 7 - i ) * a[0] + i * a[1] + 3 ) / 7;
					else
					{
						for ( int i = 1; i < 5; i++ )
							a[i + 1] = ( ( 5 - i ) * a[0] + i * a[1] + 2 ) / 5;
						a[6] = 0;
						a[7] = 255;
					}
					const uint64_t bits = (uint64_t)RdU16( s + 2 ) | ( (uint64_t)RdU16( s + 4 ) << 16 ) | ( (uint64_t)RdU16( s + 6 ) << 32 );
					for ( int t = 0; t < 16; t++ )
						tex[t][3] = (uint8_t)a[( bits >> ( 3 * t ) ) & 7];
				}
				for ( int t = 0; t < 16; t++ )
				{
					const int x = bx + ( t & 3 ), y = by + ( t >> 2 );
					if ( x < w && y < h )
						memcpy( o + ( (size_t)y * w + x ) * 4, tex[t], 4 );
				}
			}
	}
	else
	{
		for ( size_t i = 0, nPix = (size_t)w * h; i < nPix; i++, s += -bb )
		{
			uint8_t *q = o + i * 4;
			switch ( fmt )
			{
			case FMT_RGBA8888: q[0] = s[0]; q[1] = s[1]; q[2] = s[2]; q[3] = s[3]; break;
			case FMT_ABGR8888: q[0] = s[3]; q[1] = s[2]; q[2] = s[1]; q[3] = s[0]; break;
			case FMT_ARGB8888: q[0] = s[1]; q[1] = s[2]; q[2] = s[3]; q[3] = s[0]; break;
			case FMT_BGRA8888: q[0] = s[2]; q[1] = s[1]; q[2] = s[0]; q[3] = s[3]; break;
			case FMT_BGRX8888: q[0] = s[2]; q[1] = s[1]; q[2] = s[0]; q[3] = 255; break;
			case FMT_RGB888: q[0] = s[0]; q[1] = s[1]; q[2] = s[2]; q[3] = 255; break;
			case FMT_BGR888: q[0] = s[2]; q[1] = s[1]; q[2] = s[0]; q[3] = 255; break;
			}
		}
	}
	pOut->w = w;
	pOut->h = h;
	pOut->p = o;
	return NULL;
}

// bilinear sample tables for one axis (pixel centres aligned, edges clamped), 8-bit weights
static void AxisTaps( int nSrc, int nDst, int *pI0, int *pW )
{
	for ( int i = 0; i < nDst; i++ )
	{
		float f = ( i + 0.5f ) * nSrc / nDst - 0.5f;
		if ( f < 0 )
			f = 0;
		int i0 = (int)f;
		if ( i0 > nSrc - 1 )
			i0 = nSrc - 1;
		int wt = (int)( ( f - i0 ) * 256.0f + 0.5f );
		if ( i0 == nSrc - 1 )
			wt = 0;
		pI0[i] = i0;
		pW[i] = wt;	// weight of i0 + 1
	}
}

// bilinear resize of src into a nW x nH premultiplied-alpha RGBA8 image (premultiplied so transparent texels don't
// bleed their colour into the edges)
static bool ResizePremul( const Image_t &src, int nW, int nH, Image_t *pOut )
{
	int *pXi = (int *)malloc( sizeof( int ) * ( nW * 2 + nH * 2 ) );
	uint16_t *pPre = (uint16_t *)malloc( (size_t)src.w * src.h * 4 * sizeof( uint16_t ) );
	pOut->p = (uint8_t *)malloc( (size_t)nW * nH * 4 );
	if ( !pXi || !pPre || !pOut->p )
	{
		free( pXi ); free( pPre ); free( pOut->p );
		pOut->p = NULL;
		return false;
	}
	int *pXw = pXi + nW, *pYi = pXw + nW, *pYw = pYi + nH;
	AxisTaps( src.w, nW, pXi, pXw );
	AxisTaps( src.h, nH, pYi, pYw );
	for ( size_t i = 0, nPix = (size_t)src.w * src.h; i < nPix; i++ )	// premultiply, 16-bit fixed point
	{
		const uint8_t *s = src.p + i * 4;
		for ( int c = 0; c < 3; c++ )
			pPre[i * 4 + c] = (uint16_t)( ( s[c] * s[3] * 257 + 127 ) / 255 );	// c * a / 255, 0..65535
		pPre[i * 4 + 3] = (uint16_t)( s[3] * 257 );
	}
	for ( int y = 0; y < nH; y++ )
	{
		const int y0 = pYi[y], y1 = y0 + 1 < src.h ? y0 + 1 : y0, wy = pYw[y];
		const uint16_t *r0 = pPre + (size_t)y0 * src.w * 4, *r1 = pPre + (size_t)y1 * src.w * 4;
		uint8_t *o = pOut->p + (size_t)y * nW * 4;
		for ( int x = 0; x < nW; x++, o += 4 )
		{
			const int x0 = pXi[x], x1 = x0 + 1 < src.w ? x0 + 1 : x0, wx = pXw[x];
			for ( int c = 0; c < 4; c++ )
			{
				const uint32_t top = r0[x0 * 4 + c] * ( 256 - wx ) + r0[x1 * 4 + c] * wx;
				const uint32_t bot = r1[x0 * 4 + c] * ( 256 - wx ) + r1[x1 * 4 + c] * wx;
				const uint64_t v = (uint64_t)top * ( 256 - wy ) + (uint64_t)bot * wy;	// 65535 * 65536 max
				o[c] = (uint8_t)( ( v + ( 257u << 15 ) ) / ( 257u << 16 ) );
			}
		}
	}
	pOut->w = nW;
	pOut->h = nH;
	free( pXi );
	free( pPre );
	return true;
}

static inline void PutU32BE( uint8_t *p, uint32_t v ) { p[0] = (uint8_t)( v >> 24 ); p[1] = (uint8_t)( v >> 16 ); p[2] = (uint8_t)( v >> 8 ); p[3] = (uint8_t)v; }

// 8-bit RGB PNG: per-row adaptive filter (None/Sub/Up/Paeth, smallest sum of |residual|), one zlib IDAT
static const char *EncodePNG( const uint8_t *rgb, int w, int h, uint8_t **ppPng, size_t *pnPng )
{
	const size_t nStride = (size_t)w * 3, nRaw = ( nStride + 1 ) * h;
	uint8_t *pRaw = (uint8_t *)malloc( nRaw );
	uint8_t *pTry = (uint8_t *)malloc( nStride * 4 );
	uLongf nZ = compressBound( (uLong)nRaw );
	uint8_t *pPng = (uint8_t *)malloc( nZ + 64 );
	if ( !pRaw || !pTry || !pPng )
	{
		free( pRaw ); free( pTry ); free( pPng );
		return "out of memory";
	}
	for ( int y = 0; y < h; y++ )
	{
		const uint8_t *cur = rgb + y * nStride, *up = y ? cur - nStride : NULL;
		uint32_t nBest = 0xffffffff;
		int nBestF = 0;
		for ( int f = 0; f < 4; f++ )
		{
			uint8_t *t = pTry + f * nStride;
			uint32_t nSum = 0;
			for ( size_t i = 0; i < nStride; i++ )
			{
				const int a = i >= 3 ? cur[i - 3] : 0, b = up ? up[i] : 0, c = ( up && i >= 3 ) ? up[i - 3] : 0;
				int pred = 0;
				if ( f == 1 )
					pred = a;
				else if ( f == 2 )
					pred = b;
				else if ( f == 3 )
				{
					const int p = a + b - c, pa = abs( p - a ), pb = abs( p - b ), pc = abs( p - c );
					pred = ( pa <= pb && pa <= pc ) ? a : ( pb <= pc ? b : c );
				}
				t[i] = (uint8_t)( cur[i] - pred );
				nSum += t[i] < 128 ? t[i] : 256 - t[i];
			}
			if ( nSum < nBest )
			{
				nBest = nSum;
				nBestF = f;
			}
		}
		uint8_t *r = pRaw + y * ( nStride + 1 );
		r[0] = (uint8_t)( nBestF == 3 ? 4 : nBestF );	// PNG filter types 0, 1, 2, 4
		memcpy( r + 1, pTry + nBestF * nStride, nStride );
	}
	free( pTry );
	static const uint8_t s_Sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
	uint8_t *p = pPng;
	memcpy( p, s_Sig, 8 );
	p += 8;
	// IHDR
	PutU32BE( p, 13 );
	memcpy( p + 4, "IHDR", 4 );
	PutU32BE( p + 8, (uint32_t)w );
	PutU32BE( p + 12, (uint32_t)h );
	p[16] = 8; p[17] = 2; p[18] = 0; p[19] = 0; p[20] = 0;	// 8-bit RGB, deflate, adaptive filtering, no interlace
	PutU32BE( p + 21, (uint32_t)crc32( 0, p + 4, 17 ) );
	p += 25;
	// IDAT
	uint8_t *pIdat = p;
	if ( compress2( pIdat + 8, &nZ, pRaw, (uLong)nRaw, 6 ) != Z_OK )
	{
		free( pRaw ); free( pPng );
		return "deflate failed";
	}
	free( pRaw );
	PutU32BE( pIdat, (uint32_t)nZ );
	memcpy( pIdat + 4, "IDAT", 4 );
	PutU32BE( pIdat + 8 + nZ, (uint32_t)crc32( 0, pIdat + 4, (uInt)( nZ + 4 ) ) );
	p = pIdat + 12 + nZ;
	// IEND
	PutU32BE( p, 0 );
	memcpy( p + 4, "IEND", 4 );
	PutU32BE( p + 8, (uint32_t)crc32( 0, p + 4, 4 ) );
	p += 12;
	*ppPng = pPng;
	*pnPng = (size_t)( p - pPng );
	return NULL;
}

// the whole splash: pBg/pLoad = the two VTF files' bytes. On success *ppPng is a malloc'd PNG file image.
static const char *Generate( const uint8_t *pBg, size_t nBg, const uint8_t *pLoad, size_t nLoad, uint8_t **ppPng, size_t *pnPng )
{
	const int W = 1920, H = 1080;
	Image_t bg, load, bgS, loadS;
	bg.p = load.p = bgS.p = loadS.p = NULL;
	const char *pErr = DecodeVTF( pBg, nBg, &bg );
	if ( !pErr )
		pErr = DecodeVTF( pLoad, nLoad, &load );
	if ( !pErr )
	{
		for ( size_t i = 0, nPix = (size_t)bg.w * bg.h; i < nPix; i++ )
			bg.p[i * 4 + 3] = 255;	// the background is drawn opaque
		if ( !ResizePremul( bg, W, H, &bgS ) || !ResizePremul( load, load.w * 3 / 2, load.h * 3 / 2, &loadS ) )
			pErr = "out of memory";
		else if ( loadS.w > W || loadS.h > H )
			pErr = "loading graphic larger than the splash";
	}
	uint8_t *pRgb = NULL;
	if ( !pErr && !( pRgb = (uint8_t *)malloc( (size_t)W * H * 3 ) ) )
		pErr = "out of memory";
	if ( !pErr )
	{
		const int x0 = W - loadS.w, y0 = H - loadS.h;
		for ( int y = 0; y < H; y++ )
			for ( int x = 0; x < W; x++ )
			{
				const uint8_t *s = bgS.p + ( (size_t)y * W + x ) * 4;
				uint8_t *o = pRgb + ( (size_t)y * W + x ) * 3;
				if ( x >= x0 && y >= y0 )
				{
					const uint8_t *l = loadS.p + ( (size_t)( y - y0 ) * loadS.w + ( x - x0 ) ) * 4;	// premultiplied
					for ( int c = 0; c < 3; c++ )
					{
						const int v = l[c] + ( s[c] * ( 255 - l[3] ) + 127 ) / 255;
						o[c] = (uint8_t)( v > 255 ? 255 : v );
					}
				}
				else
				{
					o[0] = s[0]; o[1] = s[1]; o[2] = s[2];
				}
			}
		pErr = EncodePNG( pRgb, W, H, ppPng, pnPng );
	}
	free( pRgb );
	free( bg.p ); free( load.p ); free( bgS.p ); free( loadS.p );
	return pErr;
}

} // namespace WebOSSplash

#endif // WEBOS_SPLASHGEN_H
