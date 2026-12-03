//========= webOS port ========================================================//
//
// Purpose: builds a short black H.264 MP4 at exactly N frames per second, for the panel refresh-rate lock
// (webos_panelrate.cpp): the TV's graphics plane takes the timing of the last video played.
// 640x360 constrained baseline, one IDR frame (x264's black frame, stored run-length) and then P frames whose
// macroblocks are all skipped (one written per frame, frame_num counting up). The SPS carries the rate in its
// VUI timing and a level that allows it; the MP4 has one stts entry of delta 1 at timescale N.
// Self-contained and engine-free. Only engine/webos_panelrate.cpp includes it.
//
//=============================================================================//
#ifndef WEBOS_CLIPGEN_H
#define WEBOS_CLIPGEN_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace WebOSClip
{

enum { WIDTH = 640, HEIGHT = 360, MB_W = 40, MB_H = 23, MIN_HZ = 1, MAX_HZ = 1000 };

// growable byte buffer, big-endian writers, MP4 boxes
struct Out_t
{
	uint8_t *p;
	int n, cap;
	bool bFail;
};

static inline void Put( Out_t &o, const void *pData, int nBytes )
{
	if ( o.bFail )
		return;
	if ( o.n + nBytes > o.cap )
	{
		int nCap = o.cap ? o.cap * 2 : 4096;
		while ( nCap < o.n + nBytes )
			nCap *= 2;
		uint8_t *pNew = (uint8_t *)realloc( o.p, nCap );
		if ( !pNew )
		{
			o.bFail = true;
			return;
		}
		o.p = pNew;
		o.cap = nCap;
	}
	memcpy( o.p + o.n, pData, nBytes );
	o.n += nBytes;
}
static inline void U8( Out_t &o, uint32_t v ) { uint8_t b = (uint8_t)v; Put( o, &b, 1 ); }
static inline void U16( Out_t &o, uint32_t v ) { U8( o, v >> 8 ); U8( o, v ); }
static inline void U32( Out_t &o, uint32_t v ) { U16( o, v >> 16 ); U16( o, v ); }
static inline void Zeros( Out_t &o, int n ) { while ( n-- > 0 ) U8( o, 0 ); }
static inline void Tag( Out_t &o, const char *p ) { Put( o, p, 4 ); }
// opens a box (size patched by End); returns its offset
static inline int Box( Out_t &o, const char *pType ) { const int nAt = o.n; U32( o, 0 ); Tag( o, pType ); return nAt; }
static inline int FullBox( Out_t &o, const char *pType, uint32_t nVersionFlags ) { const int nAt = Box( o, pType ); U32( o, nVersionFlags ); return nAt; }
static inline void End( Out_t &o, int nAt )
{
	if ( o.bFail )
		return;
	const uint32_t n = o.n - nAt;
	o.p[nAt] = (uint8_t)( n >> 24 ); o.p[nAt + 1] = (uint8_t)( n >> 16 ); o.p[nAt + 2] = (uint8_t)( n >> 8 ); o.p[nAt + 3] = (uint8_t)n;
}
static inline void Matrix( Out_t &o )
{
	static const uint32_t m[9] = { 0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000 };
	for ( int i = 0; i < 9; i++ )
		U32( o, m[i] );
}

// RBSP bit writer
struct Bits_t
{
	uint8_t b[64];
	int nBits;
};
static inline void Bit( Bits_t &w, uint32_t v, int n )
{
	while ( n-- > 0 )
	{
		const int i = w.nBits >> 3;
		if ( !( w.nBits & 7 ) )
			w.b[i] = 0;
		if ( ( v >> n ) & 1 )
			w.b[i] |= 0x80 >> ( w.nBits & 7 );
		w.nBits++;
	}
}
static inline void UE( Bits_t &w, uint32_t v )
{
	int nLen = 0;
	for ( uint32_t t = v + 1; t > 1; t >>= 1 )
		nLen++;
	Bit( w, 0, nLen );
	Bit( w, v + 1, nLen + 1 );
}
static inline void SE( Bits_t &w, int v ) { UE( w, v > 0 ? 2 * v - 1 : -2 * v ); }
// rbsp_trailing_bits, then the NAL payload with emulation prevention; returns its length
static inline int Finish( Bits_t &w, uint8_t *pOut )
{
	Bit( w, 1, 1 );
	while ( w.nBits & 7 )
		Bit( w, 0, 1 );
	int n = 0, nZeros = 0;
	for ( int i = 0; i < w.nBits / 8; i++ )
	{
		if ( nZeros >= 2 && w.b[i] <= 3 )
		{
			pOut[n++] = 3;
			nZeros = 0;
		}
		pOut[n++] = w.b[i];
		nZeros = w.b[i] ? 0 : nZeros + 1;
	}
	return n;
}

// smallest level whose frame size and macroblock rate allow WIDTH x HEIGHT at nHz (Table A-1)
static inline int Level( int nHz )
{
	static const struct { int nLevel, nMaxMBPS, nMaxFS; } s_Levels[] = {
		{ 10, 1485, 99 }, { 11, 3000, 396 }, { 12, 6000, 396 }, { 13, 11880, 396 }, { 20, 11880, 396 }, { 21, 19800, 792 },
		{ 22, 20250, 1620 }, { 30, 40500, 1620 }, { 31, 108000, 3600 }, { 32, 216000, 5120 }, { 40, 245760, 8192 },
		{ 42, 522240, 8704 }, { 50, 589824, 22080 }, { 51, 983040, 36864 }, { 52, 2073600, 36864 } };
	for ( int i = 0; i < (int)( sizeof( s_Levels ) / sizeof( s_Levels[0] ) ); i++ )
		if ( s_Levels[i].nMaxFS >= MB_W * MB_H && s_Levels[i].nMaxMBPS >= MB_W * MB_H * nHz )
			return s_Levels[i].nLevel;
	return 52;
}

// SPS NAL. log2_max_frame_num 4 and pic_order_cnt_type 2 are what the stored IDR slice was encoded for.
static inline int SPS( uint8_t *pOut, int nHz )
{
	Bits_t w;
	w.nBits = 0;
	Bit( w, 0x67, 8 );			// nal_ref_idc 3, SPS
	Bit( w, 66, 8 );			// profile_idc: baseline
	Bit( w, 0xc0, 8 );			// constraint_set0/1: constrained baseline
	Bit( w, Level( nHz ), 8 );
	UE( w, 0 );					// seq_parameter_set_id
	UE( w, 0 );					// log2_max_frame_num_minus4
	UE( w, 2 );					// pic_order_cnt_type
	UE( w, 1 );					// max_num_ref_frames
	Bit( w, 0, 1 );				// gaps_in_frame_num_value_allowed_flag
	UE( w, MB_W - 1 );
	UE( w, MB_H - 1 );
	Bit( w, 1, 1 );				// frame_mbs_only_flag
	Bit( w, 1, 1 );				// direct_8x8_inference_flag
	Bit( w, 1, 1 );				// frame_cropping_flag: bottom, in 2-line units
	UE( w, 0 ); UE( w, 0 ); UE( w, 0 ); UE( w, ( MB_H * 16 - HEIGHT ) / 2 );
	Bit( w, 1, 1 );				// vui_parameters_present_flag
	Bit( w, 1, 1 ); Bit( w, 1, 8 );	// aspect_ratio_idc 1 (square pixels)
	Bit( w, 0, 3 );				// overscan, video_signal_type, chroma_loc_info
	Bit( w, 1, 1 );				// timing_info_present_flag: a frame is two ticks of 1 / (2 N)
	Bit( w, 1, 32 );
	Bit( w, 2 * nHz, 32 );
	Bit( w, 1, 1 );				// fixed_frame_rate_flag
	Bit( w, 0, 3 );				// nal_hrd, vcl_hrd, pic_struct_present
	Bit( w, 1, 1 );				// bitstream_restriction_flag
	Bit( w, 1, 1 );				// motion_vectors_over_pic_boundaries_flag
	UE( w, 0 ); UE( w, 0 );		// max_bytes_per_pic_denom, max_bits_per_mb_denom
	UE( w, 11 ); UE( w, 11 );	// log2_max_mv_length_horizontal / vertical
	UE( w, 0 );					// max_num_reorder_frames
	UE( w, 1 );					// max_dec_frame_buffering
	return Finish( w, pOut );
}

// PPS NAL (x264's): CAVLC, pic_init_qp 23, chroma_qp_index_offset -2, deblocking_filter_control_present
static const uint8_t s_PPS[] = { 0x68, 0xce, 0x0f, 0x2c, 0x80 };

// IDR slice NAL (x264's black 640x360 frame), as header bytes and runs
static inline int IDR( uint8_t *pOut )
{
	static const uint8_t s_Head[] = { 0x65, 0x88, 0x84, 0x08, 0xf2, 0x62, 0x80, 0x00, 0x9e, 0xfc };
	int n = 0;
	memcpy( pOut, s_Head, sizeof( s_Head ) );
	n += sizeof( s_Head );
	for ( int i = 0; i < 38; i++ )
		pOut[n++] = 0x9c;
	pOut[n++] = 0x9d;
	for ( int i = 0; i < 220; i++ )
	{
		pOut[n++] = 0x75;
		pOut[n++] = 0xd7;
		pOut[n++] = i < 219 ? 0x5d : 0x5e;
	}
	return n;	// 709
}
enum { IDR_SIZE = 709 };

// P slice NAL, every macroblock skipped (a copy of the previous frame). A reference picture, so frame_num counts up.
static inline int PSlice( uint8_t *pOut, int nFrame )
{
	Bits_t w;
	w.nBits = 0;
	Bit( w, 0x41, 8 );			// nal_ref_idc 2, non-IDR slice
	UE( w, 0 );					// first_mb_in_slice
	UE( w, 5 );					// slice_type: P (all slices)
	UE( w, 0 );					// pic_parameter_set_id
	Bit( w, nFrame & 15, 4 );	// frame_num
	Bit( w, 0, 3 );				// num_ref_idx_active_override, ref_pic_list_modification_l0, adaptive_ref_pic_marking
	SE( w, 0 );					// slice_qp_delta
	UE( w, 1 );					// disable_deblocking_filter_idc
	UE( w, MB_W * MB_H );		// mb_skip_run
	return Finish( w, pOut );
}

// The clip for nHz (MIN_HZ..MAX_HZ): malloc'd MP4 bytes, NULL on failure. About 1.5 s long (*pflSeconds).
static inline uint8_t *Build( int nHz, int *pnSize, float *pflSeconds )
{
	if ( nHz < MIN_HZ || nHz > MAX_HZ )
		return NULL;
	const int nFrames = ( 3 * nHz + 1 ) / 2 > 2 ? ( 3 * nHz + 1 ) / 2 : 2;
	uint8_t sps[64], pps[8], idr[IDR_SIZE], p[16];
	const int nSPS = SPS( sps, nHz );
	memcpy( pps, s_PPS, sizeof( s_PPS ) );
	const int nPPS = sizeof( s_PPS );
	const int nIDR = IDR( idr );

	Out_t o = { NULL, 0, 0, false };
	int a = Box( o, "ftyp" );
	Tag( o, "isom" ); U32( o, 0x200 ); Tag( o, "isom" ); Tag( o, "iso2" ); Tag( o, "avc1" ); Tag( o, "mp41" );
	End( o, a );

	const uint32_t nMovieMs = (uint32_t)( ( nFrames * 1000LL + nHz / 2 ) / nHz );
	const int nMoov = Box( o, "moov" );
	a = FullBox( o, "mvhd", 0 );
	U32( o, 0 ); U32( o, 0 ); U32( o, 1000 ); U32( o, nMovieMs ); U32( o, 0x10000 ); U16( o, 0x100 ); Zeros( o, 10 );
	Matrix( o ); Zeros( o, 24 ); U32( o, 2 );
	End( o, a );
	const int nTrak = Box( o, "trak" );
	a = FullBox( o, "tkhd", 3 );	// enabled, in movie
	U32( o, 0 ); U32( o, 0 ); U32( o, 1 ); U32( o, 0 ); U32( o, nMovieMs ); Zeros( o, 8 ); U16( o, 0 ); U16( o, 0 ); U16( o, 0 ); U16( o, 0 );
	Matrix( o ); U32( o, WIDTH << 16 ); U32( o, HEIGHT << 16 );
	End( o, a );
	const int nMdia = Box( o, "mdia" );
	a = FullBox( o, "mdhd", 0 );
	U32( o, 0 ); U32( o, 0 ); U32( o, nHz ); U32( o, nFrames ); U16( o, 0x55c4 /* und */ ); U16( o, 0 );
	End( o, a );
	a = FullBox( o, "hdlr", 0 );
	U32( o, 0 ); Tag( o, "vide" ); Zeros( o, 12 ); Put( o, "VideoHandler", 13 );
	End( o, a );
	const int nMinf = Box( o, "minf" );
	a = FullBox( o, "vmhd", 1 );
	Zeros( o, 8 );
	End( o, a );
	const int nDinf = Box( o, "dinf" );
	a = FullBox( o, "dref", 0 );
	U32( o, 1 );
	End( o, FullBox( o, "url ", 1 ) );	// data in this file
	End( o, a );
	End( o, nDinf );
	const int nStbl = Box( o, "stbl" );
	const int nStsd = FullBox( o, "stsd", 0 );
	U32( o, 1 );
	const int nAvc1 = Box( o, "avc1" );
	Zeros( o, 6 ); U16( o, 1 );		// data_reference_index
	Zeros( o, 16 ); U16( o, WIDTH ); U16( o, HEIGHT ); U32( o, 0x480000 ); U32( o, 0x480000 ); U32( o, 0 ); U16( o, 1 );
	Zeros( o, 32 ); U16( o, 0x18 ); U16( o, 0xffff );
	a = Box( o, "avcC" );
	U8( o, 1 ); U8( o, sps[1] ); U8( o, sps[2] ); U8( o, sps[3] ); U8( o, 0xff /* 4-byte NAL lengths */ );
	U8( o, 0xe1 ); U16( o, nSPS ); Put( o, sps, nSPS );
	U8( o, 1 ); U16( o, nPPS ); Put( o, pps, nPPS );
	End( o, a );
	End( o, nAvc1 );
	End( o, nStsd );
	a = FullBox( o, "stts", 0 );
	U32( o, 1 ); U32( o, nFrames ); U32( o, 1 );
	End( o, a );
	a = FullBox( o, "stss", 0 );
	U32( o, 1 ); U32( o, 1 );
	End( o, a );
	a = FullBox( o, "stsc", 0 );
	U32( o, 1 ); U32( o, 1 ); U32( o, nFrames ); U32( o, 1 );
	End( o, a );
	a = FullBox( o, "stsz", 0 );
	U32( o, 0 ); U32( o, nFrames );
	U32( o, 4 + nIDR );
	for ( int i = 1; i < nFrames; i++ )
		U32( o, 4 + PSlice( p, i ) );
	End( o, a );
	a = FullBox( o, "stco", 0 );
	U32( o, 1 );
	const int nChunkOffsetAt = o.n;
	U32( o, 0 );
	End( o, a );
	End( o, nStbl );
	End( o, nMinf );
	End( o, nMdia );
	End( o, nTrak );
	End( o, nMoov );

	a = Box( o, "mdat" );
	if ( !o.bFail )
	{
		const uint32_t nData = o.n;
		o.p[nChunkOffsetAt] = (uint8_t)( nData >> 24 ); o.p[nChunkOffsetAt + 1] = (uint8_t)( nData >> 16 );
		o.p[nChunkOffsetAt + 2] = (uint8_t)( nData >> 8 ); o.p[nChunkOffsetAt + 3] = (uint8_t)nData;
	}
	U32( o, nIDR ); Put( o, idr, nIDR );
	for ( int i = 1; i < nFrames; i++ )
	{
		const int n = PSlice( p, i );
		U32( o, n ); Put( o, p, n );
	}
	End( o, a );

	if ( o.bFail )
	{
		free( o.p );
		return NULL;
	}
	*pnSize = o.n;
	if ( pflSeconds )
		*pflSeconds = (float)nFrames / nHz;
	return o.p;
}

// writes the clip for nHz to pPath; false on failure
static inline bool Write( const char *pPath, int nHz, float *pflSeconds )
{
	int nSize = 0;
	uint8_t *pData = Build( nHz, &nSize, pflSeconds );
	if ( !pData )
		return false;
	FILE *f = fopen( pPath, "wb" );
	bool bOk = f && fwrite( pData, 1, nSize, f ) == (size_t)nSize;
	if ( f && fclose( f ) != 0 )
		bOk = false;
	free( pData );
	return bOk;
}

} // namespace WebOSClip

#endif // WEBOS_CLIPGEN_H
