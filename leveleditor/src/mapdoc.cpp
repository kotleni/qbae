// Map document IO and demo content generation.
// .map format references: entity blocks { "key" "value" ... brush blocks },
// brush faces "( x y z ) ( x y z ) ( x y z ) texture 0 0 0 0.5 0.5 0".
#include "mapdoc.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <sys/stat.h>

static bool EnsureDir( const std::string &path )
{
	return mkdir( path.c_str(), 0755 ) == 0 || true; // best effort, parent must exist
}

static std::string FmtNum( float v )
{
	if ( v == (float)(int)v ) {
		char buf[32];
		snprintf( buf, sizeof( buf ), "%d", (int)v );
		return buf;
	}
	char buf[64];
	snprintf( buf, sizeof( buf ), "%g", (double)v );
	return buf;
}

static std::string EscQuote( const std::string &s )
{
	std::string out;
	for ( char c : s ) {
		if ( c == '"' ) {
			out += "\\\"";
		} else {
			out += c;
		}
	}
	return out;
}

struct FVec { float x, y, z; };
static FVec Sub( FVec a, FVec b ) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
static FVec Cross( FVec a, FVec b )
{
	return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
}
static float Dot( FVec a, FVec b ) { return a.x * b.x + a.y * b.y + a.z * b.z; }

static void WriteBrushBlock( std::ostream &out, const Brush &b )
{
	const float x0 = b.mn.x, y0 = b.mn.y, z0 = b.mn.z;
	const float x1 = b.mx.x, y1 = b.mx.y, z1 = b.mx.z;
	const FVec c[8] = {
		{ x0, y0, z0 }, { x1, y0, z0 }, { x1, y1, z0 }, { x0, y1, z0 },
		{ x0, y0, z1 }, { x1, y0, z1 }, { x1, y1, z1 }, { x0, y1, z1 }
	};
	const int faces[6][3] = {
		{ 4, 5, 6 }, // top +z
		{ 0, 1, 2 }, // bottom -z
		{ 1, 2, 6 }, // +x
		{ 0, 3, 7 }, // -x
		{ 3, 2, 6 }, // +y
		{ 0, 1, 5 }, // -y
	};
	const FVec center{ ( x0 + x1 ) * 0.5f, ( y0 + y1 ) * 0.5f, ( z0 + z1 ) * 0.5f };

	out << "{\n";
	for ( const auto &f : faces ) {
		FVec p[3] = { c[f[0]], c[f[1]], c[f[2]] };
		FVec n = Cross( Sub( p[1], p[0] ), Sub( p[2], p[0] ) );
		FVec fc{ ( p[0].x + p[1].x + p[2].x ) / 3, ( p[0].y + p[1].y + p[2].y ) / 3, ( p[0].z + p[1].z + p[2].z ) / 3 };
		if ( Dot( n, Sub( fc, center ) ) > 0 ) {
			std::swap( p[1], p[2] );
		}
		out << "( " << FmtNum( p[0].x ) << ' ' << FmtNum( p[0].y ) << ' ' << FmtNum( p[0].z ) << " ) "
		    << "( " << FmtNum( p[1].x ) << ' ' << FmtNum( p[1].y ) << ' ' << FmtNum( p[1].z ) << " ) "
		    << "( " << FmtNum( p[2].x ) << ' ' << FmtNum( p[2].y ) << ' ' << FmtNum( p[2].z ) << " ) "
		    << b.texture << " 0 0 0 0.5 0.5\n";
	}
	out << "}\n";
}

static void WriteKv( std::ostream &out, const std::map<std::string, std::string> &kv )
{
	for ( const auto &e : kv ) {
		out << '"' << EscQuote( e.first ) << "\" \"" << EscQuote( e.second ) << "\"\n";
	}
}

static bool WriteMapDoc( std::ostream &out, const MapDoc &doc )
{

	// worldspawn entity with all world brushes
	out << "{\n\"classname\" \"worldspawn\"\n\"message\" \"qbae custom demo\"\n";
	for ( const Brush &b : doc.brushes ) {
		if ( b.classname.empty() ) {
			WriteBrushBlock( out, b );
		}
	}
	out << "}\n";

	// brush entities: group consecutive brushes sharing classname+kv
	for ( size_t i = 0; i < doc.brushes.size(); ) {
		const Brush &first = doc.brushes[i];
		if ( first.classname.empty() ) {
			i++;
			continue;
		}
		out << "{\n\"classname\" \"" << EscQuote( first.classname ) << "\"\n";
		WriteKv( out, first.kv );
		size_t j = i;
		while ( j < doc.brushes.size() && doc.brushes[j].classname == first.classname && doc.brushes[j].kv == first.kv ) {
			WriteBrushBlock( out, doc.brushes[j] );
			j++;
		}
		out << "}\n";
		i = j;
	}

	// point entities
	for ( const Entity &e : doc.entities ) {
		out << "{\n\"classname\" \"" << EscQuote( e.classname ) << "\"\n";
		out << "\"origin\" \"" << FmtNum( e.origin.x ) << ' ' << FmtNum( e.origin.y ) << ' ' << FmtNum( e.origin.z ) << "\"\n";
		WriteKv( out, e.kv );
		out << "}\n";
	}
	return (bool)out;
}

bool SaveMapFile( const MapDoc &doc, const std::string &path, std::string &err )
{
	std::ofstream out( path );
	if ( !out ) {
		err = "cannot open for writing: " + path;
		return false;
	}
	if ( !WriteMapDoc( out, doc ) ) {
		err = "write failed: " + path;
		return false;
	}
	return true;
}

bool SerializeMap( const MapDoc &doc, std::string &out )
{
	std::ostringstream ss;
	if ( !WriteMapDoc( ss, doc ) ) {
		return false;
	}
	out = ss.str();
	return true;
}

// ---- loading -------------------------------------------------------------

static bool ParseQuotedPair( const std::string &line, std::string &key, std::string &value )
{
	auto readQuoted = []( const std::string &s, size_t &pos, std::string &out ) -> bool {
		while ( pos < s.size() && ( s[pos] == ' ' || s[pos] == '\t' ) ) pos++;
		if ( pos >= s.size() || s[pos] != '"' ) return false;
		pos++;
		out.clear();
		while ( pos < s.size() ) {
			char c = s[pos++];
			if ( c == '\\' && pos < s.size() ) {
				out += s[pos++];
			} else if ( c == '"' ) {
				return true;
			} else {
				out += c;
			}
		}
		return false;
	};
	size_t pos = 0;
	return readQuoted( line, pos, key ) && readQuoted( line, pos, value );
}

static std::string Trim( const std::string &s )
{
	size_t a = s.find_first_not_of(" \t\r\n");
	if ( a == std::string::npos ) return "";
	size_t b = s.find_last_not_of(" \t\r\n");
	return s.substr( a, b - a + 1 );
}

bool LoadMapFile( MapDoc &doc, const std::string &path, std::string &err )
{
	std::ifstream in( path );
	if ( !in ) {
		err = "cannot open for reading: " + path;
		return false;
	}
	doc = MapDoc();
	// base name from filename
	{
		std::string base = path.substr( path.find_last_of("/\\") + 1 );
		auto dot = base.rfind('.');
		doc.name = ( dot == std::string::npos ) ? base : base.substr( 0, dot );
		doc.filePath = path;
	}

	enum Ctx { Outside, InEntity, InBrush } ctx = Outside;
	std::map<std::string, std::string> entKv;
	std::vector<Brush> entBrushes;
	bool haveBrush = false;
	Brush curBrush;
	float mnx = 1e30f, mny = 1e30f, mnz = 1e30f, mxx = -1e30f, mxy = -1e30f, mxz = -1e30f;
	bool firstFace = true;
	std::string line;
	int lineno = 0;
	while ( std::getline( in, line ) ) {
		lineno++;
		std::string t = Trim( line );
		if ( t.empty() || t[0] == '/' ) {
			continue;
		}
		if ( ctx == Outside ) {
			if ( t == "{" ) {
				entKv.clear();
				entBrushes.clear();
				ctx = InEntity;
			}
			continue;
		}
		if ( ctx == InEntity ) {
			if ( t == "{" ) {
				curBrush = Brush();
				mnx = mny = mnz = 1e30f;
				mxx = mxy = mxz = -1e30f;
				firstFace = true;
				ctx = InBrush;
			} else if ( t == "}" ) {
				std::string cn = entKv.count( "classname" ) ? entKv["classname"] : "";
				entKv.erase( "classname" );
				if ( !entBrushes.empty() ) {
					for ( Brush &b : entBrushes ) {
						b.classname = ( cn == "worldspawn" ) ? "" : cn;
						b.kv = entKv;
						doc.brushes.push_back( b );
					}
				} else if ( cn != "worldspawn" ) {
					Entity e;
					e.classname = cn.empty() ? "info_notnull" : cn;
					auto oi = entKv.find( "origin" );
					if ( oi != entKv.end() ) {
						float ox = 0, oy = 0, oz = 0;
						sscanf( oi->second.c_str(), "%f %f %f", &ox, &oy, &oz );
						e.origin = { ox, oy, oz };
						entKv.erase( oi );
					}
					e.kv = entKv;
					doc.entities.push_back( e );
				}
				ctx = Outside;
			} else if ( t[0] == '"' ) {
				std::string k, v;
				if ( ParseQuotedPair( t, k, v ) ) {
					entKv[k] = v;
				}
			}
			continue;
		}
		// InBrush
		if ( t == "}" ) {
			if ( haveBrush ) {
				curBrush.mn = { mnx, mny, mnz };
				curBrush.mx = { mxx, mxy, mxz };
				entBrushes.push_back( curBrush );
			}
			ctx = InEntity;
		} else if ( t[0] == '(' ) {
			float px[9];
			char tex[256];
			int n = sscanf( t.c_str(), "(%f %f %f ) (%f %f %f ) (%f %f %f ) %255s",
				&px[0], &px[1], &px[2], &px[3], &px[4], &px[5], &px[6], &px[7], &px[8], tex );
			if ( n >= 10 ) {
				for ( int i = 0; i < 9; i += 3 ) {
					mnx = std::min( mnx, px[i] ); mxx = std::max( mxx, px[i] );
					mny = std::min( mny, px[i + 1] ); mxy = std::max( mxy, px[i + 1] );
					mnz = std::min( mnz, px[i + 2] ); mxz = std::max( mxz, px[i + 2] );
				}
				if ( firstFace ) {
					curBrush.texture = tex;
					firstFace = false;
				}
				haveBrush = true;
			}
		}
	}
	if ( ctx != Outside ) {
		err = "unexpected end of file (unclosed block) in " + path;
		return false;
	}
	(void)lineno;
	return true;
}

// ---- demo content --------------------------------------------------------

static Brush Box( float x0, float y0, float z0, float x1, float y1, float z1, const char *tex )
{
	Brush b;
	b.mn = { x0, y0, z0 };
	b.mx = { x1, y1, z1 };
	b.texture = tex;
	return b;
}

MapDoc MakeDemoMap()
{
	MapDoc doc;
	doc.name = "demo";

	// room shell: 1024x1024 interior, 384 high, 64 thick walls
	doc.brushes.push_back( Box( -512, -512, -64, 512, 512, 0, "custom/floor01" ) );      // floor
	doc.brushes.push_back( Box( -512, -512, 384, 512, 512, 448, "custom/ceil01" ) );     // ceiling
	doc.brushes.push_back( Box( -576, 512, 0, 576, 576, 384, "custom/wall01" ) );        // north (overlaps corners)
	doc.brushes.push_back( Box( -576, -576, 0, 576, -512, 384, "custom/wall01" ) );      // south (overlaps corners)
	doc.brushes.push_back( Box( 512, -512, 0, 576, 512, 384, "custom/wall01" ) );        // east
	doc.brushes.push_back( Box( -576, -512, 0, -512, 512, 384, "custom/wall01" ) );      // west
	// central platform
	doc.brushes.push_back( Box( -192, -192, 96, 192, 192, 160, "custom/trim01" ) );
	// steps up the south side of the platform
	for ( int i = 0; i < 4; i++ ) {
		float y0 = -448 + i * 64;
		doc.brushes.push_back( Box( -96, y0, 0, 96, y0 + 64, (float)( ( i + 1 ) * 32 ), "custom/trim01" ) );
	}
	// corner pillars
	const float px[2] = { -384, 384 };
	for ( float cx : px ) {
		for ( float cy : px ) {
			doc.brushes.push_back( Box( cx - 32, cy - 32, 0, cx + 32, cy + 32, 384, "custom/trim01" ) );
		}
	}

	auto spawn = [&]( float x, float y, float z ) {
		Entity e;
		e.classname = "info_player_deathmatch";
		e.origin = { x, y, z };
		doc.entities.push_back( e );
	};
	// keep spawn footprints (player bbox +-24) clear of pillars/steps/walls
	spawn( -464, -464, 32 ); spawn( 464, -464, 32 ); spawn( -464, 464, 32 ); spawn( 464, 464, 32 );
	spawn( -128, -128, 192 ); spawn( 128, 128, 192 ); spawn( -256, -448, 32 ); spawn( 0, 448, 32 );

	auto light = [&]( float x, float y, float z, const char *inten ) {
		Entity e;
		e.classname = "light";
		e.origin = { x, y, z };
		e.kv["light"] = inten;
		e.kv["_color"] = "1 1 1";
		doc.entities.push_back( e );
	};
	light( -256, -256, 320, "600" );
	light( 256, 256, 320, "600" );
	light( -256, 256, 320, "400" );
	light( 256, -256, 320, "400" );
	light( 0, 0, 340, "300" );

	auto item = [&]( const char *cn, float x, float y, float z ) {
		Entity e;
		e.classname = cn;
		e.origin = { x, y, z };
		doc.entities.push_back( e );
	};
	item( "item_gauntlet", 0, 0, 176 );
	item( "weapon_rocketlauncher", -128, 128, 176 );
	item( "item_health_small", -384, 0, 24 );
	item( "item_health_small", 384, 0, 24 );

	return doc;
}

// ---- procedural textures -------------------------------------------------

struct Lcg {
	uint32_t s;
	explicit Lcg( uint32_t seed ) : s( seed ) {}
	uint32_t Next() { s = s * 1664525u + 1013904223u; return s >> 16; }
	int Range( int lo, int hi ) { return lo + (int)( Next() % (uint32_t)( hi - lo + 1 ) ); }
};

static bool WriteTGA24( const std::string &path, int w, int h, const std::vector<unsigned char> &rgb )
{
	std::ofstream out( path, std::ios::binary );
	if ( !out ) return false;
	unsigned char header[18] = { 0 };
	header[2] = 2; // uncompressed true-color
	header[12] = (unsigned char)( w & 255 );
	header[13] = (unsigned char)( w >> 8 );
	header[14] = (unsigned char)( h & 255 );
	header[15] = (unsigned char)( h >> 8 );
	header[16] = 24;
	header[17] = 0x20; // top-left origin
	out.write( (const char *)header, 18 );
	// TGA stores BGR; write rows top-to-bottom
	for ( int i = 0; i < w * h; i++ ) {
		unsigned char b = rgb[i * 3 + 2], g = rgb[i * 3 + 1], r = rgb[i * 3 + 0];
		out.put( (char)b ); out.put( (char)g ); out.put( (char)r );
	}
	return (bool)out;
}

static void PutPx( std::vector<unsigned char> &img, int w, int x, int y, int r, int g, int b )
{
	size_t o = ( (size_t)y * w + x ) * 3;
	img[o] = (unsigned char)std::max( 0, std::min( 255, r ) );
	img[o + 1] = (unsigned char)std::max( 0, std::min( 255, g ) );
	img[o + 2] = (unsigned char)std::max( 0, std::min( 255, b ) );
}

bool WriteDemoTextures( const std::string &dir, std::string &err )
{
	const int S = 256;
	Lcg rng( 12345 );

	auto noise = [&]() { return rng.Range( -10, 10 ); };

	// floor01: 2x2 checker tiles with grout
	{
		std::vector<unsigned char> img( (size_t)S * S * 3 );
		for ( int y = 0; y < S; y++ ) for ( int x = 0; x < S; x++ ) {
			bool tile = ( ( x / 128 ) + ( y / 128 ) ) & 1;
			int base = tile ? 96 : 78;
			int n = noise();
			int r = base + n, g = base - 6 + n, b = base - 20 + n;
			if ( x % 128 < 4 || y % 128 < 4 ) { r = 52; g = 48; b = 42; }
			PutPx( img, S, x, y, r, g, b );
		}
		if ( !WriteTGA24( dir + "/floor01.tga", S, S, img ) ) { err = "cannot write floor01.tga"; return false; }
	}
	// wall01: brick courses
	{
		std::vector<unsigned char> img( (size_t)S * S * 3 );
		for ( int y = 0; y < S; y++ ) for ( int x = 0; x < S; x++ ) {
			int row = y / 32;
			int off = ( row & 1 ) ? 32 : 0;
			int bx = ( x + off ) % 64;
			int jit = ( ( row * 7 + ( x + off ) / 64 * 13 ) % 5 - 2 ) * 5;
			int n = noise();
			int r = 112 + jit + n, g = 74 + jit + n, b = 60 + jit + n;
			if ( y % 32 < 3 || bx < 3 ) { r = 62; g = 56; b = 50; }
			PutPx( img, S, x, y, r, g, b );
		}
		if ( !WriteTGA24( dir + "/wall01.tga", S, S, img ) ) { err = "cannot write wall01.tga"; return false; }
	}
	// trim01: dark metal bands + rivets
	{
		std::vector<unsigned char> img( (size_t)S * S * 3 );
		for ( int y = 0; y < S; y++ ) for ( int x = 0; x < S; x++ ) {
			int n = noise() / 2;
			int v = 56 + n + ( ( y % 64 < 40 ) ? 8 : -6 );
			int r = v, g = v + 2, b = v + 6;
			if ( ( x % 64 == 32 || x % 64 == 33 ) && ( y % 64 == 32 || y % 64 == 33 ) ) { r = 150; g = 155; b = 165; }
			PutPx( img, S, x, y, r, g, b );
		}
		if ( !WriteTGA24( dir + "/trim01.tga", S, S, img ) ) { err = "cannot write trim01.tga"; return false; }
	}
	// ceil01: dark ceiling tiles
	{
		std::vector<unsigned char> img( (size_t)S * S * 3 );
		for ( int y = 0; y < S; y++ ) for ( int x = 0; x < S; x++ ) {
			int n = noise() / 2;
			int v = 64 + n;
			if ( x % 64 < 3 || y % 64 < 3 ) v = 38;
			PutPx( img, S, x, y, v, v, v + 4 );
		}
		if ( !WriteTGA24( dir + "/ceil01.tga", S, S, img ) ) { err = "cannot write ceil01.tga"; return false; }
	}
	// light01: bright ceiling light panel
	{
		std::vector<unsigned char> img( (size_t)S * S * 3 );
		for ( int y = 0; y < S; y++ ) for ( int x = 0; x < S; x++ ) {
			int edge = std::min( std::min( x, y ), std::min( S - 1 - x, S - 1 - y ) );
			int v = edge < 10 ? 110 : 238;
			PutPx( img, S, x, y, v, v, v - 8 );
		}
		if ( !WriteTGA24( dir + "/light01.tga", S, S, img ) ) { err = "cannot write light01.tga"; return false; }
	}
	return true;
}

bool WriteCustomShader( const std::string &scriptsDir, std::string &err )
{
	std::ofstream out( scriptsDir + "/custom.shader" );
	if ( !out ) { err = "cannot write custom.shader"; return false; }
	out << "// custom demo surfaces (authored for qbae leveleditor)\n"
	    << "custom/floor01\n{\n\tsurfaceparm solid\n}\n"
	    << "custom/wall01\n{\n\tsurfaceparm solid\n}\n"
	    << "custom/trim01\n{\n\tsurfaceparm solid\n}\n"
	    << "custom/ceil01\n{\n\tsurfaceparm solid\n}\n"
	    << "custom/light01\n{\n\tsurfaceparm solid\n}\n"
	    << "custom/nodraw\n{\n\tsurfaceparm nodraw\n\tsurfaceparm nonsolid\n}\n"
	    << "custom/clip\n{\n\tsurfaceparm nodraw\n\tsurfaceparm nonsolid\n\tsurfaceparm playerclip\n}\n";
	return (bool)out;
}

// ---- TGA loading (preview) ------------------------------------------------

bool LoadTGAFile( const std::string &path, int &w, int &h, std::vector<unsigned char> &rgba, std::string &err )
{
	std::ifstream in( path, std::ios::binary );
	if ( !in ) { err = "cannot open " + path; return false; }
	unsigned char hdr[18];
	if ( !in.read( (char *)hdr, 18 ) ) { err = "truncated header: " + path; return false; }
	const int idLen = hdr[0];
	const int colorMapType = hdr[1];
	const int imageType = hdr[2];
	w = hdr[12] | ( hdr[13] << 8 );
	h = hdr[14] | ( hdr[15] << 8 );
	const int bpp = hdr[16];
	const unsigned char desc = hdr[17];
	if ( colorMapType != 0 ) { err = "colormapped TGA not supported: " + path; return false; }
	if ( imageType != 2 && imageType != 10 ) { err = "unsupported TGA type " + std::to_string( imageType ) + ": " + path; return false; }
	if ( bpp != 24 && bpp != 32 ) { err = "unsupported TGA bpp " + std::to_string( bpp ) + ": " + path; return false; }
	if ( w <= 0 || h <= 0 ) { err = "bad TGA dimensions: " + path; return false; }
	in.seekg( idLen, std::ios::cur );

	const int bytesPP = bpp / 8;
	const bool topOrigin = ( desc & 0x20 ) != 0;
	const bool rightOrigin = ( desc & 0x10 ) != 0;
	rgba.assign( (size_t)w * h * 4, 0 );

	auto putPixel = [&]( size_t idx, const unsigned char *bgra ) {
		// idx is in file order (row-major from origin corner)
		int fx = (int)( idx % (size_t)w );
		int fy = (int)( idx / (size_t)w );
		int x = rightOrigin ? ( w - 1 - fx ) : fx;
		int y = topOrigin ? fy : ( h - 1 - fy );
		unsigned char *dst = &rgba[ ( (size_t)y * w + x ) * 4 ];
		dst[0] = bgra[2]; dst[1] = bgra[1]; dst[2] = bgra[0];
		dst[3] = ( bytesPP == 4 ) ? bgra[3] : 255;
	};

	const size_t total = (size_t)w * h;
	if ( imageType == 2 ) {
		std::vector<unsigned char> px( (size_t)bytesPP );
		for ( size_t i = 0; i < total; i++ ) {
			if ( !in.read( (char *)px.data(), bytesPP ) ) { err = "truncated pixel data: " + path; return false; }
			putPixel( i, px.data() );
		}
	} else { // RLE
		size_t i = 0;
		unsigned char packetHdr;
		std::vector<unsigned char> px( (size_t)bytesPP );
		while ( i < total ) {
			if ( !in.read( (char *)&packetHdr, 1 ) ) { err = "truncated RLE data: " + path; return false; }
			const int count = ( packetHdr & 0x7F ) + 1;
			const bool run = ( packetHdr & 0x80 ) != 0;
			if ( !in.read( (char *)px.data(), bytesPP ) ) { err = "truncated RLE data: " + path; return false; }
			if ( run ) {
				for ( int k = 0; k < count && i < total; k++, i++ ) putPixel( i, px.data() );
			} else {
				for ( int k = 0; k < count && i < total; k++, i++ ) {
					putPixel( i, px.data() );
					if ( k + 1 < count && !in.read( (char *)px.data(), bytesPP ) ) { err = "truncated RLE data: " + path; return false; }
				}
			}
		}
	}
	return true;
}
