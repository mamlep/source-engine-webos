// webOS / Mali: selective 16-bit maths in translated fragment shaders.
//
// The DX9 bytecode translator emits every fragment shader as "precision highp float". On Mali Bifrost
// 16-bit (mediump) arithmetic runs at twice the rate of 32-bit, but declaring everything mediump is not an
// option: positions, texture coordinates, distances and light maths do not fit a 16-bit float.
//
// This pass rewrites the generated GLSL text statement by statement with a per-component data flow:
//   - values derived from texcoord varyings (oT*), gl_FragCoord or anything not understood stay highp
//   - texture sample results and colour varyings start out mediump
//   - constants (pc[], literal vectors) take the precision of whatever they are combined with
//   - a statement runs at mediump only when no operand is highp and it has no operation that is
//     sensitive to 16-bit range (division, normalize, inversesqrt, pow, exp/log, ...)
// Each temporary rN gets a mediump twin rNm; mediump statements read constants from a second uniform
// array "pcm" that the GL layer fills with the same values (so constants used at highp stay exact).
// When a highp statement reads components that only exist in the twin, a widening copy is emitted.
//
// Run() returns false (shader left untouched) whenever something is not recognised.
// WEBOS_FRAG_PRECISION=0 turns the pass off.

#include <deque>
#include <string>
#include <vector>

namespace WebOSFragPrec
{

enum { ST_H = 0, ST_M = 1, ST_MS = 2, ST_N = 3 };	// highp only, mediump only, mediump + synced highp copy, constant (valid in both)

struct Reg_t
{
	std::string name;
	unsigned char st[4];
	unsigned char bnd[4];	// highp value known to lie in [0,1] (a saturate, or a product of such): may be narrowed when used as a scalar
};

struct Stats_t
{
	int nMedium, nHigh, nConst, nSync;
};

static inline bool IsIdStart( char c ) { return ( c >= 'a' && c <= 'z' ) || ( c >= 'A' && c <= 'Z' ) || c == '_'; }
static inline bool IsIdChar( char c ) { return IsIdStart( c ) || ( c >= '0' && c <= '9' ); }
static inline bool IsDigit( char c ) { return c >= '0' && c <= '9'; }

static bool IsRegName( const std::string &id )
{
	if ( id == "atomic_temp_var" )
		return true;
	if ( id.size() < 2 || id[0] != 'r' )
		return false;
	for ( size_t i = 1; i < id.size(); i++ )
		if ( !IsDigit( id[i] ) )
			return false;
	return true;
}

static bool IsNumbered( const std::string &id, const char *pPrefix )
{
	const size_t n = strlen( pPrefix );
	if ( id.size() <= n || id.compare( 0, n, pPrefix ) != 0 )
		return false;
	for ( size_t i = n; i < id.size(); i++ )
		if ( !IsDigit( id[i] ) )
			return false;
	return true;
}

static int CompIndex( char c )
{
	switch ( c )
	{
	case 'x': return 0;
	case 'y': return 1;
	case 'z': return 2;
	case 'w': return 3;
	}
	return -1;
}

// component mask of an optional ".xyzw" swizzle starting at s[pos]; advances pos past it. No swizzle = all four.
static bool ReadSwizzle( const std::string &s, size_t &pos, unsigned &mask )
{
	mask = 0xF;
	if ( pos < s.size() && s[pos] == '.' )
	{
		size_t p = pos + 1;
		unsigned m = 0;
		int n = 0;
		while ( p < s.size() && IsIdChar( s[p] ) )
		{
			int c = CompIndex( s[p] );
			if ( c < 0 )
				return false;
			m |= 1u << c;
			p++;
			n++;
		}
		if ( n < 1 || n > 4 )
			return false;
		mask = m;
		pos = p;
	}
	return true;
}

static Reg_t *FindReg( std::deque< Reg_t > &regs, const std::string &name, bool bAdd )
{
	for ( size_t i = 0; i < regs.size(); i++ )
		if ( regs[i].name == name )
			return &regs[i];
	if ( !bAdd )
		return NULL;
	Reg_t r;
	r.name = name;
	r.st[0] = r.st[1] = r.st[2] = r.st[3] = ST_H;
	r.bnd[0] = r.bnd[1] = r.bnd[2] = r.bnd[3] = 0;
	regs.push_back( r );
	return &regs.back();
}

static std::string MaskString( unsigned mask )
{
	std::string s;
	if ( mask & 1 ) s += 'x';
	if ( mask & 2 ) s += 'y';
	if ( mask & 4 ) s += 'z';
	if ( mask & 8 ) s += 'w';
	return s;
}

static bool IsDangerousFn( const std::string &id )
{
	static const char *const s_names[] = { "normalize", "inversesqrt", "sqrt", "pow", "exp", "exp2", "log", "log2", "length", "distance", "reflect", "refract",
		"sin", "cos", "tan", "asin", "acos", "atan", "dFdx", "dFdy", "fwidth", "mod", "cross", "faceforward", "smoothstep", NULL };
	for ( int i = 0; s_names[i]; i++ )
		if ( id == s_names[i] )
			return true;
	return false;
}

static bool IsSafeFn( const std::string &id )
{
	static const char *const s_names[] = { "dot", "clamp", "min", "max", "abs", "mix", "vec2", "vec3", "vec4", "floor", "fract", "sign", "step", "float", NULL };
	for ( int i = 0; s_names[i]; i++ )
		if ( id == s_names[i] )
			return true;
	return false;
}

struct Operand_t
{
	size_t pos, len;	// identifier position in the statement text
	int kind;			// 0 register, 1 pc, 2 literal constant vector (pdN)
	Reg_t *pReg;
	unsigned mask;
	bool bDemote;		// highp, but a bounded scalar: can be narrowed instead of forcing the statement to highp
};

// Analyses an expression. Returns false if it contains something the pass does not understand.
static bool ScanExpr( const std::string &s, size_t from, size_t to, std::deque< Reg_t > &regs, std::vector< Operand_t > &ops, bool &bHigh, bool &bMedium, bool &bSoftHigh )
{
	size_t i = from;
	while ( i < to )
	{
		const char c = s[i];
		if ( c == '/' )
		{
			bHigh = true;
			i++;
			continue;
		}
		if ( IsDigit( c ) || ( c == '.' && i + 1 < to && IsDigit( s[i + 1] ) ) )
		{
			// numeric literal (also 1.0e-5 forms)
			while ( i < to && ( IsIdChar( s[i] ) || s[i] == '.' || ( ( s[i] == '-' || s[i] == '+' ) && ( s[i - 1] == 'e' || s[i - 1] == 'E' ) ) ) )
				i++;
			continue;
		}
		if ( c == '.' && i + 1 < to && IsIdStart( s[i + 1] ) )
		{
			// a swizzle on something that is not a tracked register (pc[n].xyz, oT3.xy, pd0.w)
			i++;
			while ( i < to && IsIdChar( s[i] ) )
			{
				if ( CompIndex( s[i] ) < 0 )
					return false;
				i++;
			}
			continue;
		}
		if ( !IsIdStart( c ) )
		{
			i++;
			continue;
		}
		size_t j = i;
		while ( j < to && IsIdChar( s[j] ) )
			j++;
		const std::string id = s.substr( i, j - i );
		size_t k = j;
		while ( k < to && s[k] == ' ' )
			k++;
		const bool bCall = ( k < to && s[k] == '(' );
		if ( bCall )
		{
			if ( IsDangerousFn( id ) )
				bHigh = true;
			else if ( !IsSafeFn( id ) )
				return false;	// texture() is handled by the caller; anything else is unknown
			i = j;
			continue;
		}
		Operand_t op;
		op.pos = i;
		op.len = j - i;
		op.pReg = NULL;
		op.mask = 0xF;
		op.bDemote = false;
		if ( IsRegName( id ) )
		{
			size_t p = j;
			if ( !ReadSwizzle( s, p, op.mask ) )
				return false;
			op.kind = 0;
			op.pReg = FindReg( regs, id, true );
			const bool bScalar = ( op.mask & ( op.mask - 1 ) ) == 0;
			for ( int cidx = 0; cidx < 4; cidx++ )
			{
				if ( !( op.mask & ( 1u << cidx ) ) )
					continue;
				const int st = op.pReg->st[cidx];
				if ( st == ST_H )
				{
					if ( bScalar && op.pReg->bnd[cidx] )
					{
						op.bDemote = true;
						bSoftHigh = true;
					}
					else
						bHigh = true;
				}
				else if ( st == ST_M || st == ST_MS )
					bMedium = true;
			}
			ops.push_back( op );
			i = p;
			continue;
		}
		if ( id == "pc" )
		{
			if ( j >= to || s[j] != '[' )
				return false;
			op.kind = 1;
			ops.push_back( op );
			i = j;
			continue;
		}
		if ( IsNumbered( id, "pd" ) )
		{
			op.kind = 2;
			ops.push_back( op );
			i = j;
			continue;
		}
		if ( id == "_gl_FrontColor" || id == "_gl_FrontSecondaryColor" )
		{
			bMedium = true;
			i = j;
			continue;
		}
		if ( IsNumbered( id, "oT" ) || id == "_gl_FogFragCoord" || id == "gl_FragCoord" )
		{
			bHigh = true;
			i = j;
			continue;
		}
		return false;	// unknown identifier
	}
	return true;
}

// the statement with every operand switched to its mediump twin
static std::string RewriteMedium( const std::string &s, const std::vector< Operand_t > &ops )
{
	std::string out;
	size_t last = 0;
	for ( size_t i = 0; i < ops.size(); i++ )
	{
		const Operand_t &op = ops[i];
		out.append( s, last, op.pos + op.len - last );
		out += 'm';
		last = op.pos + op.len;
	}
	out.append( s, last, std::string::npos );
	return out;
}

static void EmitSyncs( std::string &out, const std::vector< Operand_t > &ops, Stats_t &stats )
{
	for ( size_t i = 0; i < ops.size(); i++ )
	{
		if ( ops[i].kind != 0 )
			continue;
		Reg_t *r = ops[i].pReg;
		unsigned need = 0;
		for ( int c = 0; c < 4; c++ )
			if ( ( ops[i].mask & ( 1u << c ) ) && r->st[c] == ST_M )
			{
				need |= 1u << c;
				r->st[c] = ST_MS;
			}
		if ( need )
		{
			const std::string m = MaskString( need );
			out += "\t" + r->name + "." + m + " = " + r->name + "m." + m + ";\n";
			stats.nSync++;
		}
	}
}

static bool NameExcluded( const std::string &src )
{
	// shaders that sample depth or do shadow maths through ordinary texture reads
	static const char *const s_excl[] = { "depth", "shadow", "water", "flashlight", "preload", NULL };
	size_t p = src.find( "ps-file " );
	if ( p == std::string::npos )
		return true;
	p += 8;
	size_t e = src.find_first_of( " \n", p );
	const std::string name = src.substr( p, e == std::string::npos ? std::string::npos : e - p );
	for ( int i = 0; s_excl[i]; i++ )
		if ( name.find( s_excl[i] ) != std::string::npos )
			return true;
	return false;
}

#ifdef WEBOS_FRAGPREC_DEBUG
#define FP_FAIL( l ) do { fprintf( stderr, "fragprec: gave up at line %d: %s\n", __LINE__, std::string( l ).c_str() ); return false; } while ( 0 )
#else
#define FP_FAIL( l ) return false
#endif
// Returns true and fills 'out' if the shader was rewritten.
static bool Run( const char *pSrc, int nLen, std::string &out, Stats_t &stats )
{
	std::string line;
	const std::string src( pSrc, nLen );
	memset( &stats, 0, sizeof( stats ) );
	if ( src.find( "precision highp float;" ) == std::string::npos || NameExcluded( src ) )
		FP_FAIL( line );
	const size_t nMain = src.find( "void main()" );
	if ( nMain == std::string::npos )
		FP_FAIL( line );
	size_t nBodyStart = src.find( '{', nMain );
	if ( nBodyStart == std::string::npos )
		FP_FAIL( line );
	nBodyStart = src.find( '\n', nBodyStart );
	if ( nBodyStart == std::string::npos )
		FP_FAIL( line );
	nBodyStart++;

	std::deque< Reg_t > regs;	// a deque: Reg_t pointers stay valid while a statement adds registers
	std::string body;
	bool bUsesPcm = false;
	static const char s_szDiscard[] = "if( gl_FragData[0].a < alpha_ref ) { discard; };";

	size_t pos = nBodyStart;
	while ( pos < src.size() )
	{
		size_t eol = src.find( '\n', pos );
		if ( eol == std::string::npos )
			eol = src.size();
		line = src.substr( pos, eol - pos );
		pos = eol + 1;
		// trim
		size_t a = line.find_first_not_of( " \t\r" );
		if ( a == std::string::npos )
		{
			body += "\n";
			continue;
		}
		size_t b = line.find_last_not_of( " \t\r" );
		const std::string t = line.substr( a, b - a + 1 );
		if ( t.compare( 0, 2, "//" ) == 0 || t == "}" || t == "{" )
		{
			body += line + "\n";
			continue;
		}
		if ( t == s_szDiscard )
		{
			body += line + "\n";
			continue;
		}
		if ( t.find( '{' ) != std::string::npos || t.find( '}' ) != std::string::npos || t.compare( 0, 2, "if" ) == 0 || t.compare( 0, 3, "for" ) == 0
			|| t.compare( 0, 4, "else" ) == 0 || t.compare( 0, 5, "while" ) == 0 || t.compare( 0, 6, "return" ) == 0 || t.compare( 0, 7, "discard" ) == 0 || t[0] == '#' )
			FP_FAIL( line );	// control flow: the data flow below is straight-line only
		if ( t[t.size() - 1] != ';' )
			FP_FAIL( line );
		if ( regs.size() > 56 )
			FP_FAIL( line );	// very large shaders are left alone

		// declarations
		if ( t.compare( 0, 5, "vec4 " ) == 0 )
		{
			size_t j = 5;
			while ( j < t.size() && IsIdChar( t[j] ) )
				j++;
			const std::string id = t.substr( 5, j - 5 );
			if ( IsRegName( id ) && t.substr( j ) == ";" )
			{
				FindReg( regs, id, true );
				body += line + "\n\tmediump vec4 " + id + "m;\n";
				continue;
			}
			if ( IsNumbered( id, "pd" ) && t.compare( j, 3, " = " ) == 0 )
			{
				body += line + "\n\tmediump vec4 " + id + "m" + t.substr( j ) + "\n";
				continue;
			}
			FP_FAIL( line );
		}

		// assignment
		const size_t eq = t.find( " = " );
		if ( eq == std::string::npos )
			FP_FAIL( line );
		const std::string lhs = t.substr( 0, eq );
		const size_t rhsFrom = eq + 3, rhsTo = t.size() - 1;

		// destination
		Reg_t *pDst = NULL;
		unsigned dstMask = 0xF;
		size_t dstNameLen = 0;
		bool bOutput = false;
		{
			size_t j = 0;
			while ( j < lhs.size() && IsIdChar( lhs[j] ) )
				j++;
			const std::string id = lhs.substr( 0, j );
			if ( IsRegName( id ) )
			{
				size_t p = j;
				if ( !ReadSwizzle( lhs, p, dstMask ) || p != lhs.size() )
					FP_FAIL( line );
				pDst = FindReg( regs, id, true );
				dstNameLen = j;
			}
			else if ( lhs.compare( 0, 13, "gl_FragData[0" ) == 0 || lhs.compare( 0, 12, "gl_FragDepth" ) == 0 )
				bOutput = true;
			else
				FP_FAIL( line );
		}

		// texture sample: the coordinates are read at highp, the result is a mediump value
		size_t r0 = rhsFrom;
		while ( r0 < rhsTo && t[r0] == ' ' )
			r0++;
		if ( t.compare( r0, 7, "texture" ) == 0 )
		{
			size_t open = t.find( '(', r0 );
			size_t comma = t.find( ',', r0 );
			size_t close = t.rfind( ')', rhsTo );
			if ( !pDst || dstMask != 0xF || open == std::string::npos || comma == std::string::npos || close == std::string::npos || close < comma )
				FP_FAIL( line );
			// only a plain texture( samplerN, coords ) call, nothing after it
			if ( t.compare( r0, open - r0, "texture" ) != 0 || t.find_first_not_of( ' ', close + 1 ) != rhsTo )
				FP_FAIL( line );
			std::vector< Operand_t > ops;
			bool bH = false, bM = false, bSoft = false;
			if ( !ScanExpr( t, comma + 1, close, regs, ops, bH, bM, bSoft ) )
				FP_FAIL( line );
			EmitSyncs( body, ops, stats );
			body += "\t" + lhs.substr( 0, dstNameLen ) + "m" + t.substr( dstNameLen ) + "\n";
			for ( int c = 0; c < 4; c++ )
			{
				pDst->st[c] = ST_M;
				pDst->bnd[c] = 0;
			}
			stats.nMedium++;
			continue;
		}

		std::vector< Operand_t > ops;
		bool bH = false, bM = false, bSoft = false;
		if ( !ScanExpr( t, rhsFrom, rhsTo, regs, ops, bH, bM, bSoft ) )
			FP_FAIL( line );
		if ( lhs.compare( 0, 12, "gl_FragDepth" ) == 0 )
			bH = true;

		// is the result itself in [0,1]? A saturate of anything, or a plain product of bounded values
		bool bBounded = false;
		{
			const std::string rhs = t.substr( rhsFrom, rhsTo - rhsFrom );
			static const char s_szSatTail[] = ", 0.0, 1.0 )";
			if ( rhs.compare( 0, 7, "clamp( " ) == 0 && rhs.size() > sizeof( s_szSatTail ) && rhs.compare( rhs.size() - ( sizeof( s_szSatTail ) - 1 ), std::string::npos, s_szSatTail ) == 0 )
				bBounded = true;
			else if ( ops.size() == 2 && ops[0].kind == 0 && ops[1].kind == 0 && rhs.find( " * " ) != std::string::npos
				&& rhs.find_first_of( "+-/(," ) == std::string::npos )
			{
				bBounded = true;
				for ( int o = 0; o < 2; o++ )
					for ( int c = 0; c < 4; c++ )
						if ( ( ops[o].mask & ( 1u << c ) ) && !ops[o].pReg->bnd[c] )
							bBounded = false;
			}
		}

		if ( !bH && bSoft )
		{
			if ( bM )
			{
				// narrow the bounded scalar factors so the statement can run at mediump
				for ( size_t i = 0; i < ops.size(); i++ )
				{
					if ( !ops[i].bDemote )
						continue;
					Reg_t *r = ops[i].pReg;
					for ( int c = 0; c < 4; c++ )
						if ( ( ops[i].mask & ( 1u << c ) ) && r->st[c] == ST_H )
						{
							const char comp[2] = { "xyzw"[c], 0 };
							body += "\t" + r->name + "m." + comp + " = " + r->name + "." + comp + ";\n";
							r->st[c] = ST_N;
							stats.nSync++;
						}
				}
			}
			else
				bH = true;
		}

		if ( bH || ( bOutput && !bM ) )
		{
			EmitSyncs( body, ops, stats );
			body += line + "\n";
			if ( pDst )
				for ( int c = 0; c < 4; c++ )
					if ( dstMask & ( 1u << c ) )
					{
						pDst->st[c] = ST_H;
						pDst->bnd[c] = bBounded;
					}
			stats.nHigh++;
			continue;
		}

		// the mediump form: every operand's twin, then the destination's (it is left of all operands, so inserting
		// after the rewrite does not move them)
		std::string med = RewriteMedium( t, ops );
		for ( size_t i = 0; i < ops.size(); i++ )
			if ( ops[i].kind == 1 )
				bUsesPcm = true;
		if ( pDst )
			med.insert( dstNameLen, "m" );

		if ( bM )
		{
			body += "\t" + med + "\n";
			if ( pDst )
				for ( int c = 0; c < 4; c++ )
					if ( dstMask & ( 1u << c ) )
					{
						pDst->st[c] = ST_M;
						pDst->bnd[c] = 0;
					}
			stats.nMedium++;
		}
		else
		{
			// constants only: keep the value in both precisions
			body += line + "\n\t" + med + "\n";
			if ( pDst )
				for ( int c = 0; c < 4; c++ )
					if ( dstMask & ( 1u << c ) )
					{
						pDst->st[c] = ST_N;
						pDst->bnd[c] = bBounded;
					}
			stats.nConst++;
		}
	}

	if ( stats.nMedium == 0 )
		FP_FAIL( line );

	// header: mediump copy of the constants, mediump colour varyings
	std::string head = src.substr( 0, nBodyStart );
	if ( bUsesPcm )
	{
		static const char s_szPc[] = "uniform highp vec4 pc[";
		size_t p = head.find( s_szPc );
		if ( p == std::string::npos )
			FP_FAIL( line );
		size_t e = head.find( '\n', p );
		if ( e == std::string::npos )
			FP_FAIL( line );
		size_t close = head.find( ']', p );
		if ( close == std::string::npos || close > e )
			FP_FAIL( line );
		const std::string count = head.substr( p + sizeof( s_szPc ) - 1, close - ( p + sizeof( s_szPc ) - 1 ) );
		head.insert( e + 1, "uniform mediump vec4 pcm[" + count + "];\n" );
	}
	static const char *const s_colors[] = { "_gl_FrontColor;", "_gl_FrontSecondaryColor;", NULL };
	for ( int i = 0; s_colors[i]; i++ )
	{
		size_t p = head.find( s_colors[i] );
		while ( p != std::string::npos )
		{
			size_t ls = head.rfind( '\n', p );
			ls = ( ls == std::string::npos ) ? 0 : ls + 1;
			std::string decl = head.substr( ls, p - ls );
			if ( decl == "in vec4 " )
			{
				head.replace( ls, p - ls, "in mediump vec4 " );
				p += 8;
			}
			else if ( decl == "varying highp vec4 " )
			{
				head.replace( ls, p - ls, "varying mediump vec4 " );
				p += 2;
			}
			p = head.find( s_colors[i], p + 1 );
		}
	}
	out = head + body;
	return true;
}

}	// namespace WebOSFragPrec
