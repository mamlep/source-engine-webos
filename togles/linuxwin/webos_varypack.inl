// webOS / Mali: packs the texcoord varyings (oT0..oTn) of a shader pair into fewer vec4 slots.
//
// The translated D3D shaders pass every interpolator as a full vec4, while the fragment shader usually reads
// only some components (oT0.xy, oT4.w ...): on average 13 floats out of 22 per pair. The driver drops outputs
// that are never read but cannot shrink a vec4, so every vertex stores and every pixel interpolates the unused
// components too. Here the components a fragment shader reads are packed into "oPk" varyings. The fragment
// shader copies them back into globals named oT*; the vertex shader (one variant per packing layout) writes its
// oT* into globals and copies the needed components out at the end of main. The values are the same, only
// their slot changes.
// WEBOS_VARY_PACK=0 turns this off.

namespace WebOSVaryPack
{

static inline bool IsIdent( char c )
{
	return ( c >= 'a' && c <= 'z' ) || ( c >= 'A' && c <= 'Z' ) || ( c >= '0' && c <= '9' ) || c == '_';
}

struct Layout_t
{
	// per oT index: bit mask of the components read (0 = not a fragment input), and where each one goes
	int		mask[16];
	int		pack[16][4];	// oPk index
	int		slot[16][4];	// component in it
	int		nPacks;
	int		packSize[16];	// components per oPk (only the last can have fewer than 4)
	std::string key;		// the layout as text: identifies the vertex shader variant
};

static const char s_szComp[5] = "xyzw";

static const char *TypeName( int n )
{
	return n == 1 ? "float" : n == 2 ? "vec2" : n == 3 ? "vec3" : "vec4";
}

// Is there an "oT<number>" (whole word) at pText[i]? Returns the number (below 16) or -1; nIdLen receives the
// identifier length.
static int VaryingAt( const char *pText, int nLen, int i, int &nIdLen )
{
	if ( i + 3 > nLen || pText[i] != 'o' || pText[i + 1] != 'T' || pText[i + 2] < '0' || pText[i + 2] > '9' )
		return -1;
	if ( i > 0 && IsIdent( pText[i - 1] ) )
		return -1;
	int j = i + 2, n = 0;
	while ( j < nLen && pText[j] >= '0' && pText[j] <= '9' )
		n = n * 10 + ( pText[j++] - '0' );
	if ( j < nLen && IsIdent( pText[j] ) )
		return -1;
	nIdLen = j - i;
	return n < 16 ? n : -1;
}

// Works out the packing from the fragment shader text. False = leave this shader alone.
static bool ComputeLayout( const char *pFS, int nFS, Layout_t &lay )
{
	memset( lay.mask, 0, sizeof( lay.mask ) );
	lay.nPacks = 0;
	lay.key.clear();
	bool bDeclared[16];
	memset( bDeclared, 0, sizeof( bDeclared ) );
	int nDeclared = 0;
	for ( int i = 0; i < nFS; i++ )
	{
		int nId = 0;
		const int n = VaryingAt( pFS, nFS, i, nId );
		if ( n < 0 )
			continue;
		// declaration: "in vec4 oTn;" at the start of a line
		int ls = i;
		while ( ls > 0 && pFS[ls - 1] != '\n' )
			ls--;
		if ( i - ls == 8 && !memcmp( pFS + ls, "in vec4 ", 8 ) && i + nId < nFS && pFS[i + nId] == ';' )
		{
			if ( bDeclared[n] )
				return false;
			bDeclared[n] = true;
			nDeclared++;
			i += nId;
			continue;
		}
		int j = i + nId;
		int m = 0;
		if ( j < nFS && pFS[j] == '.' )
		{
			j++;
			while ( j < nFS && IsIdent( pFS[j] ) )
			{
				const char *q = strchr( s_szComp, pFS[j] );
				if ( !q )
				{
					m = 15;
					break;
				}
				m |= 1 << (int)( q - s_szComp );
				j++;
			}
		}
		if ( !m )
			m = 15;
		lay.mask[n] |= m;
		i += nId - 1;
	}
	if ( !nDeclared )
		return false;
	int nTotal = 0;
	for ( int n = 0; n < 16; n++ )
	{
		if ( lay.mask[n] && !bDeclared[n] )
			return false;			// used without the declaration this pass understands
		if ( bDeclared[n] && !lay.mask[n] )
			return false;			// declared but unused: leave such shaders alone
		for ( int c = 0; c < 4; c++ )
			if ( lay.mask[n] & ( 1 << c ) )
				nTotal++;
	}
	if ( ( nTotal + 3 ) / 4 >= nDeclared )
		return false;				// nothing to gain

	// Fill order: whole vec4s and pairs first (they fill slots exactly, so texture coordinates stay together),
	// then everything else in sequence.
	int nPos = 0;
	for ( int nPass = 0; nPass < 3; nPass++ )
	{
		for ( int n = 0; n < 16; n++ )
		{
			if ( !lay.mask[n] )
				continue;
			int nCount = 0;
			for ( int c = 0; c < 4; c++ )
				if ( lay.mask[n] & ( 1 << c ) )
					nCount++;
			const int nClass = ( nCount == 4 ) ? 0 : ( nCount == 2 ) ? 1 : 2;
			if ( nClass != nPass )
				continue;
			for ( int c = 0; c < 4; c++ )
			{
				if ( !( lay.mask[n] & ( 1 << c ) ) )
					continue;
				lay.pack[n][c] = nPos / 4;
				lay.slot[n][c] = nPos % 4;
				nPos++;
			}
		}
	}
	lay.nPacks = ( nPos + 3 ) / 4;
	for ( int k = 0; k < lay.nPacks; k++ )
		lay.packSize[k] = ( k == lay.nPacks - 1 && ( nPos % 4 ) ) ? ( nPos % 4 ) : 4;
	char buf[32];
	for ( int n = 0; n < 16; n++ )
	{
		if ( !lay.mask[n] )
			continue;
		for ( int c = 0; c < 4; c++ )
			if ( lay.mask[n] & ( 1 << c ) )
			{
				V_snprintf( buf, sizeof( buf ), "%d%c>%d%c ", n, s_szComp[c], lay.pack[n][c], s_szComp[lay.slot[n][c]] );
				lay.key += buf;
			}
	}
	return true;
}

static void PackDecls( const Layout_t &lay, const char *pQual, std::string &out )
{
	char buf[64];
	for ( int k = 0; k < lay.nPacks; k++ )
	{
		V_snprintf( buf, sizeof( buf ), "%s highp %s oPk%d;\n", pQual, TypeName( lay.packSize[k] ), k );
		out += buf;
	}
}

// one assignment per component; bToPack: "oPkK.s = oTn.c;" (vertex side), else "oTn.c = oPkK.s;" (fragment side)
static void Copies( const Layout_t &lay, bool bToPack, std::string &out )
{
	char a[32], b[32], buf[80];
	for ( int n = 0; n < 16; n++ )
	{
		for ( int c = 0; c < 4; c++ )
		{
			if ( !( lay.mask[n] & ( 1 << c ) ) )
				continue;
			const int k = lay.pack[n][c];
			V_snprintf( a, sizeof( a ), "oT%d.%c", n, s_szComp[c] );
			if ( lay.packSize[k] == 1 )
				V_snprintf( b, sizeof( b ), "oPk%d", k );
			else
				V_snprintf( b, sizeof( b ), "oPk%d.%c", k, s_szComp[lay.slot[n][c]] );
			V_snprintf( buf, sizeof( buf ), "%s = %s;\n", bToPack ? b : a, bToPack ? a : b );
			out += buf;
		}
	}
}

// Fragment shader text (through the precision pass or not) -> the same with packed inputs. False = could not.
static bool ApplyFS( const char *pText, int nLen, const Layout_t &lay, std::string &out )
{
	out.clear();
	out.reserve( nLen + 1024 );
	const char *pEnd = pText + nLen;
	const char *p = pText;
	bool bDeclsDone = false, bMainDone = false;
	int nRemoved = 0, nWanted = 0;
	for ( int n = 0; n < 16; n++ )
		if ( lay.mask[n] )
			nWanted++;
	while ( p < pEnd )
	{
		const char *pEol = (const char *)memchr( p, '\n', pEnd - p );
		const char *pLineEnd = pEol ? pEol : pEnd;
		const int nLine = (int)( pLineEnd - p );
		int nId = 0;
		const int n = ( !bMainDone && nLine > 8 && !memcmp( p, "in vec4 ", 8 ) ) ? VaryingAt( p, nLine, 8, nId ) : -1;
		if ( n >= 0 && 8 + nId < nLine && p[8 + nId] == ';' )
		{
			if ( !lay.mask[n] )
				return false;
			if ( !bDeclsDone )
			{
				PackDecls( lay, "in", out );
				bDeclsDone = true;
			}
			char buf[40];
			V_snprintf( buf, sizeof( buf ), "highp vec4 oT%d;", n );
			out += buf;
			nRemoved++;
		}
		else
		{
			out.append( p, nLine );
			if ( !bMainDone && nLine >= 11 && !memcmp( p, "void main()", 11 ) )
			{
				// the opening brace is on the next line
				if ( !pEol )
					return false;
				const char *q = pEol + 1;
				const char *qEol = (const char *)memchr( q, '\n', pEnd - q );
				if ( !qEol || *q != '{' )
					return false;
				out += '\n';
				out.append( q, qEol - q );
				out += '\n';
				Copies( lay, false, out );
				bMainDone = true;
				p = qEol + 1;
				continue;
			}
		}
		if ( !pEol )
			break;
		out += '\n';
		p = pEol + 1;
	}
	return bMainDone && nRemoved == nWanted;
}

// Vertex shader variant for a layout. False = could not.
static bool ApplyVS( const char *pText, int nLen, const Layout_t &lay, std::string &out )
{
	out.clear();
	out.reserve( nLen + 1024 );
	const char *pEnd = pText + nLen;
	// last closing brace = end of main
	const char *pClose = pEnd;
	while ( pClose > pText && pClose[-1] != '}' )
		pClose--;
	if ( pClose == pText )
		return false;
	pClose--;
	bool bHave[16];
	memset( bHave, 0, sizeof( bHave ) );
	const char *p = pText;
	bool bMainSeen = false;
	while ( p < pClose )
	{
		const char *pEol = (const char *)memchr( p, '\n', pClose - p );
		const char *pLineEnd = pEol ? pEol : pClose;
		const int nLine = (int)( pLineEnd - p );
		int nId = 0;
		const int n = ( !bMainSeen && nLine > 9 && !memcmp( p, "out vec4 ", 9 ) ) ? VaryingAt( p, nLine, 9, nId ) : -1;
		if ( n >= 0 && 9 + nId < nLine && p[9 + nId] == ';' )
		{
			char buf[40];
			V_snprintf( buf, sizeof( buf ), "highp vec4 oT%d;", n );
			out += buf;
			bHave[n] = true;
		}
		else
		{
			if ( !bMainSeen && nLine >= 9 && !memcmp( p, "void main", 9 ) )
			{
				bMainSeen = true;
				for ( int k = 0; k < 16; k++ )
				{
					if ( lay.mask[k] && !bHave[k] )
					{
						char buf[64];
						V_snprintf( buf, sizeof( buf ), "highp vec4 oT%d = vec4( 0.0 );\n", k );
						out += buf;
					}
				}
				PackDecls( lay, "out", out );
			}
			out.append( p, nLine );
		}
		if ( !pEol )
			break;
		out += '\n';
		p = pEol + 1;
	}
	if ( !bMainSeen )
		return false;
	Copies( lay, true, out );
	out.append( pClose, pEnd - pClose );
	return true;
}

}	// namespace WebOSVaryPack
