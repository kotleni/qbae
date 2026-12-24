// qbae level editor: minimal brush/entity editor for Quake III maps.
// Workflow: edit in 2D top view (+ simple 3D preview) -> save .map ->
// compile with the in-tree q3map2/mbspc tools -> launch in the game.
// CLI modes: --generate-demo <gameDir> | --compile <mapPath> <gameDir> [q3map2] [bspc]
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

#include <SDL2/SDL.h>

#include "imgui.h"
#include "backends/imgui_impl_sdl2.h"
#include "backends/imgui_impl_opengl3.h"
#include "backends/imgui_impl_opengl3_loader.h"

// constants/functions not covered by the stripped gl3w loader
#ifndef GL_DYNAMIC_DRAW
#define GL_DYNAMIC_DRAW 0x88E8
#endif
#ifndef GL_DEPTH_BUFFER_BIT
#define GL_DEPTH_BUFFER_BIT 0x00000100
#endif
#ifndef GL_LESS
#define GL_LESS 0x0201
#endif
typedef void (APIENTRY *PFNGLDEPTHFUNCPROC)(GLenum fence);
typedef void (APIENTRY *PFNGLCLEARDEPTHPROC)(GLclampd depth);
typedef void (APIENTRY *PFNGLDRAWARRAYSPROC)(GLenum mode, GLint first, GLsizei count);
static PFNGLDEPTHFUNCPROC pfn_glDepthFunc = nullptr;
static PFNGLCLEARDEPTHPROC pfn_glClearDepth = nullptr;
static PFNGLDRAWARRAYSPROC pfn_glDrawArrays = nullptr;

#include "mapdoc.h"

namespace fs = std::filesystem;

// ---------- settings ------------------------------------------------------

struct Settings {
	std::string q3map2Path = "q3map2";
	std::string bspcPath = "bspc";
	std::string gameDir = "~/.q3a/custom";
	std::string enginePath; // empty = auto-detect
	bool compileAas = true;
	bool snap = true;
};

static std::string ExpandHome( const std::string &path )
{
	if ( !path.empty() && path[0] == '~' ) {
		const char *home = getenv( "HOME" );
		if ( home ) {
			return std::string( home ) + path.substr( 1 );
		}
	}
	return path;
}

static std::string SettingsPath()
{
	const char *home = getenv( "HOME" );
	std::string dir = home ? std::string( home ) + "/.config/leveleditor" : ".leveleditor";
	return dir + "/settings.txt";
}

static void LoadSettings( Settings &s )
{
	std::ifstream in( SettingsPath() );
	if ( !in ) return;
	std::string line;
	while ( std::getline( in, line ) ) {
		auto eq = line.find('=');
		if ( eq == std::string::npos ) continue;
		std::string k = line.substr( 0, eq ), v = line.substr( eq + 1 );
		if ( k == "q3map2" ) s.q3map2Path = v;
		else if ( k == "bspc" ) s.bspcPath = v;
		else if ( k == "gameDir" ) s.gameDir = v;
		else if ( k == "enginePath" ) s.enginePath = v;
		else if ( k == "compileAas" ) s.compileAas = v == "1";
		else if ( k == "snap" ) s.snap = v == "1";
	}
}

static void SaveSettings( const Settings &s )
{
	std::string path = SettingsPath();
	std::error_code ec;
	fs::create_directories( fs::path( path ).parent_path(), ec );
	std::ofstream out( path );
	if ( !out ) return;
	out << "q3map2=" << s.q3map2Path << "\n"
	    << "bspc=" << s.bspcPath << "\n"
	    << "gameDir=" << s.gameDir << "\n"
	    << "enginePath=" << s.enginePath << "\n"
	    << "compileAas=" << ( s.compileAas ? 1 : 0 ) << "\n"
	    << "snap=" << ( s.snap ? 1 : 0 ) << "\n";
}

// ---------- helpers -------------------------------------------------------

static std::string ShellQuote( const std::string &s )
{
	std::string out = "'";
	for ( char c : s ) {
		if ( c == '\'' ) out += "'\\''";
		else out += c;
	}
	out += "'";
	return out;
}

static int RunCapture( const std::string &cmd, std::vector<std::string> &log )
{
	log.push_back( "$ " + cmd );
	FILE *pipe = popen( ( cmd + " 2>&1" ).c_str(), "r" );
	if ( !pipe ) {
		log.push_back( "failed to launch command" );
		return -1;
	}
	char buf[1024];
	while ( fgets( buf, sizeof( buf ), pipe ) ) {
		std::string line = buf;
		while ( !line.empty() && ( line.back() == '\n' || line.back() == '\r' ) ) line.pop_back();
		log.push_back( line );
	}
	int status = pclose( pipe );
	return WIFEXITED( status ) ? WEXITSTATUS( status ) : -1;
}

static std::string DirNameOf( const std::string &path )
{
	auto p = fs::path( path ).parent_path();
	return p.empty() ? "." : p.string();
}
static std::string BaseNameOf( const std::string &path )
{
	return fs::path( path ).filename().string();
}

static bool ToolExists( const std::string &tool, const std::string &exeDir )
{
	if ( tool.find('/') != std::string::npos ) {
		return access( ExpandHome( tool ).c_str(), X_OK ) == 0;
	}
	if ( !exeDir.empty() && access( ( exeDir + "/" + tool ).c_str(), X_OK ) == 0 ) {
		return true;
	}
	std::string cmd = "command -v " + ShellQuote( tool ) + " >/dev/null 2>&1";
	return system( cmd.c_str() ) == 0;
}

static std::string ResolveTool( const std::string &tool, const std::string &exeDir )
{
	if ( tool.find('/') != std::string::npos ) {
		// absolutize: compile commands run with cwd = game dir
		return fs::absolute( ExpandHome( tool ) ).string();
	}
	if ( !exeDir.empty() ) {
		std::string cand = exeDir + "/" + tool;
		if ( access( cand.c_str(), X_OK ) == 0 ) {
			// absolutize: compile commands run with cwd = game dir
			return fs::absolute( cand ).string();
		}
	}
	return tool; // rely on PATH
}

static std::string FindEngine( const Settings &s, const std::string &exeDir )
{
	if ( !s.enginePath.empty() ) {
		return ExpandHome( s.enginePath );
	}
	const char *home = getenv( "HOME" );
	std::string home16 = home ? std::string( home ) + "/.q3a/quake3e.x64" : "";
	const std::string candidates[] = {
		exeDir + "/../../build/release-linux-x86_64/quake3e.x64",
		"build/release-linux-x86_64/quake3e.x64",
		home16,
		"quake3e.x64",
	};
	for ( const std::string &c : candidates ) {
		if ( c.find('/') != std::string::npos && access( c.c_str(), X_OK ) == 0 ) {
			return c;
		}
	}
	return "quake3e.x64";
}

// ---------- compile / launch ----------------------------------------------

static bool SaveDocToGameDir( const MapDoc &docIn, const std::string &gameDirAbs, std::string &err, std::string &mapRel )
{
	std::error_code ec;
	fs::create_directories( fs::path( gameDirAbs ) / "maps", ec );
	fs::create_directories( fs::path( gameDirAbs ) / "scripts", ec );
	fs::create_directories( fs::path( gameDirAbs ) / "textures" / "custom", ec );
	std::string mapPath = ( fs::path( gameDirAbs ) / "maps" / ( docIn.name + ".map" ) ).string();
	MapDoc doc = docIn;
	if ( !SaveMapFile( doc, mapPath, err ) ) return false;
	mapRel = "maps/" + docIn.name + ".map";
	return true;
}

// stage bits: 1=bsp 2=vis 4=light 8=aas
static bool CompileStages( const MapDoc &doc, const Settings &settings, const std::string &exeDir,
	int stages, std::vector<std::string> &log )
{
	std::string gameDir = fs::absolute( ExpandHome( settings.gameDir ) ).string();
	std::string err, mapRel;
	if ( !SaveDocToGameDir( doc, gameDir, err, mapRel ) ) {
		log.push_back( "error: " + err );
		return false;
	}
	std::string q3map2 = ResolveTool( settings.q3map2Path, exeDir );
	if ( !ToolExists( settings.q3map2Path, exeDir ) ) {
		log.push_back( "error: q3map2 not found (" + settings.q3map2Path + ") - build it with 'make bin/q3map2' or set its path in Settings" );
		return false;
	}
	std::string basePath = DirNameOf( gameDir );
	std::string gameBase = BaseNameOf( gameDir );
	std::string common = " -game quake3 -fs_basepath " + ShellQuote( basePath ) + " -fs_game " + ShellQuote( gameBase );
	std::string mapNoExt = "maps/" + doc.name;

	auto runStage = [&]( const std::string &args ) -> bool {
		std::string cmd = "cd " + ShellQuote( gameDir ) + " && " + ShellQuote( q3map2 ) + common + " " + args;
		int rc = RunCapture( cmd, log );
		return rc == 0;
	};

	if ( ( stages & 1 ) && !runStage( "-bsp " + ShellQuote( mapRel ) ) ) {
		log.push_back( "error: q3map2 -bsp failed" );
		return false;
	}
	if ( ( stages & 2 ) && !runStage( "-vis " + ShellQuote( mapNoExt ) ) ) {
		log.push_back( "error: q3map2 -vis failed" );
		return false;
	}
	if ( ( stages & 4 ) && !runStage( "-light -fast -samples 2 -ambient 0.25 " + ShellQuote( mapNoExt ) ) ) {
		log.push_back( "error: q3map2 -light failed" );
		return false;
	}
	std::string bspPath = ( fs::path( gameDir ) / "maps" / ( doc.name + ".bsp" ) ).string();
	if ( !fs::exists( bspPath ) ) {
		log.push_back( "error: " + bspPath + " was not produced" );
		return false;
	}
	log.push_back( "compiled " + bspPath );

	if ( stages & 8 ) {
		if ( ToolExists( settings.bspcPath, exeDir ) ) {
			std::string bspc = ResolveTool( settings.bspcPath, exeDir );
			std::string cmd = "cd " + ShellQuote( gameDir ) + " && " + ShellQuote( bspc ) +
				" -bsp2aas " + ShellQuote( bspPath );
			if ( RunCapture( cmd, log ) != 0 ) {
				log.push_back( "warning: bspc (AAS) failed - map compiled without bot navigation" );
			}
		} else {
			log.push_back( "warning: bspc not found (" + settings.bspcPath + ") - skipping AAS" );
		}
	}
	return true;
}

static bool CompileMap( const MapDoc &doc, const Settings &settings, const std::string &exeDir,
	bool withAas, std::vector<std::string> &log )
{
	return CompileStages( doc, settings, exeDir, withAas ? 15 : 7, log );
}

static void LaunchGame( const Settings &settings, const std::string &exeDir, const std::string &mapName, std::vector<std::string> &log )
{
	std::string engine = FindEngine( settings, exeDir );
	std::string gameBase = BaseNameOf( ExpandHome( settings.gameDir ) );
	// launch windowed at low resolution so the editor stays usable alongside
	std::string cmd = ShellQuote( engine ) + " +set fs_game " + ShellQuote( gameBase ) +
		" +set r_fullscreen 0 +set r_mode -1 +set r_customwidth 960 +set r_customheight 540" +
		" +map " + ShellQuote( mapName ) + " >/dev/null 2>&1 &";
	log.push_back( "launch: " + cmd );
	int rc = system( cmd.c_str() );
	(void)rc;
}

static bool GenerateDemoFiles( const std::string &gameDirAbs, std::string &err, MapDoc *outDoc )
{
	std::error_code ec;
	fs::create_directories( fs::path( gameDirAbs ) / "maps", ec );
	fs::create_directories( fs::path( gameDirAbs ) / "scripts", ec );
	fs::create_directories( fs::path( gameDirAbs ) / "textures" / "custom", ec );
	MapDoc doc = MakeDemoMap();
	std::string mapPath = ( fs::path( gameDirAbs ) / "maps" / ( doc.name + ".map" ) ).string();
	if ( !SaveMapFile( doc, mapPath, err ) ) return false;
	if ( !WriteDemoTextures( ( fs::path( gameDirAbs ) / "textures" / "custom" ).string(), err ) ) return false;
	if ( !WriteCustomShader( ( fs::path( gameDirAbs ) / "scripts" ).string(), err ) ) return false;
	doc.filePath = mapPath;
	if ( outDoc ) *outDoc = doc;
	return true;
}

// ---------- editor state ----------------------------------------------------

struct EditorState {
	MapDoc doc;
	Settings settings;
	std::string exeDir;
	int selBrush = -1;
	int selEntity = -1;
	// ortho views: 0=Top(x,y) 1=Front(x,z) 2=Side(y,z), Hammer-style
	struct OrthoView {
		float cu = 0, cv = 0;   // world units at canvas center (view u,v axes)
		float scale = 0.25f;    // screen px per world unit
		bool dragging = false, panning = false;
		int resizing = -1;      // corner 0..3 or -1
		float grabU = 0, grabV = 0;                       // world uv at grab time
		float startMnU = 0, startMnV = 0, startMxU = 0, startMxV = 0; // object bounds at grab time
		float lastMx = 0, lastMy = 0;
	};
	OrthoView views[3];
	int ctxBrush = -1, ctxEntity = -1, ctxView = 0; // context-menu targets
	// 3D preview
	float camYaw = 45.0f, camPitch = -30.0f, camDist = 1800.0f;
	Vec3f camTarget{ 0, 0, 128 };
	float previewX = 0, previewY = 0, previewW = 0, previewH = 0; // screen rect (ImGui coords, y down)
	bool previewValid = false;
	std::vector<ImVec2> previewMarkers; // entity marker screen positions for this frame
	bool orbiting = false;
	std::vector<std::string> log;
	char pathBuf[512] = "";
	char newKeyBuf[128] = "";
	char newValBuf[256] = "";
};

static void LogLine( EditorState &st, const std::string &line )
{
	st.log.push_back( line );
}

static const char *kEntityPresets[] = {
	"info_player_deathmatch", "info_player_start", "light",
	"item_gauntlet", "item_health_small", "item_health_medium", "item_health_large",
	"item_armor_green", "item_armor_yellow", "item_armor_red",
	"weapon_shotgun", "weapon_rocketlauncher", "weapon_lightning", "weapon_railgun",
	"item_ammo_rockets", "item_ammo_shells", "item_quad", "item_enviro",
	"target_position", "info_notnull", nullptr
};
static const char *kTexturePresets[] = {
	"custom/floor01", "custom/wall01", "custom/trim01", "custom/ceil01",
	"custom/light01", "custom/nodraw", "custom/clip", nullptr
};

static ImU32 ColorForTexture( const std::string &tex )
{
	unsigned h = 5381;
	for ( char c : tex ) h = h * 33 + (unsigned char)c;
	float r = 0.45f + ( ( h >> 16 ) & 0xFF ) / 255.0f * 0.5f;
	float g = 0.45f + ( ( h >> 8 ) & 0xFF ) / 255.0f * 0.5f;
	float b = 0.45f + ( h & 0xFF ) / 255.0f * 0.5f;
	return ImGui::ColorConvertFloat4ToU32( ImVec4( r, g, b, 0.75f ) );
}

// ---------- 2D view ---------------------------------------------------------

// ---------- ortho views (Top/Front/Side) ----------
static const char *kViewTitles[3] = { "Top (X/Y)", "Front (X/Z)", "Side (Y/Z)" };
static const int kViewU[3] = { 0, 0, 1 }; // x, x, y
static const int kViewV[3] = { 1, 2, 2 }; // y, z, z

static float AxisOf( const Vec3f &v, int axis ) { return axis == 0 ? v.x : ( axis == 1 ? v.y : v.z ); }
static float &AxisOf( Vec3f &v, int axis ) { return axis == 0 ? v.x : ( axis == 1 ? v.y : v.z ); }

static void DrawContextPopup( EditorState &st )
{
	if ( !ImGui::BeginPopup( "##ctx" ) ) {
		return;
	}
	if ( st.ctxBrush >= 0 && st.ctxBrush < (int)st.doc.brushes.size() ) {
		Brush &b = st.doc.brushes[st.ctxBrush];
		ImGui::Text( "Brush #%d (%s)", st.ctxBrush, b.texture.c_str() );
		if ( ImGui::MenuItem( "Delete" ) ) {
			st.doc.brushes.erase( st.doc.brushes.begin() + st.ctxBrush );
			st.selBrush = -1;
		}
		if ( ImGui::MenuItem( "Duplicate" ) ) {
			Brush nb = b;
			nb.mn.x += 64; nb.mx.x += 64; nb.mn.y += 64; nb.mx.y += 64;
			st.doc.brushes.push_back( nb );
			st.selBrush = (int)st.doc.brushes.size() - 1;
		}
		ImGui::Separator();
		ImGui::Text( "Set Texture:" );
		for ( int i = 0; kTexturePresets[i]; i++ ) {
			if ( ImGui::MenuItem( kTexturePresets[i] ) ) {
				b.texture = kTexturePresets[i];
			}
		}
		ImGui::Separator();
		if ( ImGui::MenuItem( "Make World Brush" ) ) {
			b.classname.clear();
		}
		if ( ImGui::MenuItem( "Make func_wall" ) ) {
			b.classname = "func_wall";
		}
	} else if ( st.ctxEntity >= 0 && st.ctxEntity < (int)st.doc.entities.size() ) {
		Entity &e = st.doc.entities[st.ctxEntity];
		ImGui::Text( "%s", e.classname.c_str() );
		if ( ImGui::MenuItem( "Delete" ) ) {
			st.doc.entities.erase( st.doc.entities.begin() + st.ctxEntity );
			st.selEntity = -1;
		}
		if ( ImGui::MenuItem( "Duplicate" ) ) {
			Entity ne = e;
			ne.origin.x += 64; ne.origin.y += 64;
			st.doc.entities.push_back( ne );
			st.selEntity = (int)st.doc.entities.size() - 1;
		}
		ImGui::Separator();
		ImGui::Text( "Set Classname:" );
		for ( int i = 0; kEntityPresets[i]; i++ ) {
			if ( ImGui::MenuItem( kEntityPresets[i] ) ) {
				e.classname = kEntityPresets[i];
			}
		}
	}
	ImGui::Separator();
	if ( ImGui::MenuItem( "Center View Here" ) ) {
		EditorState::OrthoView &vw = st.views[st.ctxView];
		const int U = kViewU[st.ctxView], V = kViewV[st.ctxView];
		if ( st.ctxBrush >= 0 && st.ctxBrush < (int)st.doc.brushes.size() ) {
			const Brush &b = st.doc.brushes[st.ctxBrush];
			vw.cu = ( AxisOf( b.mn, U ) + AxisOf( b.mx, U ) ) * 0.5f;
			vw.cv = ( AxisOf( b.mn, V ) + AxisOf( b.mx, V ) ) * 0.5f;
		} else if ( st.ctxEntity >= 0 && st.ctxEntity < (int)st.doc.entities.size() ) {
			const Entity &e = st.doc.entities[st.ctxEntity];
			vw.cu = AxisOf( e.origin, U );
			vw.cv = AxisOf( e.origin, V );
		}
	}
	ImGui::EndPopup();
}

static void DrawOrthoView( EditorState &st, int idx, const ImVec2 &paneSize )
{
	EditorState::OrthoView &vw = st.views[idx];
	const int U = kViewU[idx], V = kViewV[idx];
	ImGui::BeginChild( kViewTitles[idx], paneSize, true );
	ImVec2 origin = ImGui::GetCursorScreenPos();
	ImVec2 size = ImGui::GetContentRegionAvail();
	ImDrawList *dl = ImGui::GetWindowDrawList();
	dl->PushClipRect( origin, ImVec2( origin.x + size.x, origin.y + size.y ), true );

	auto toScreen = [&]( float wu, float wv ) {
		return ImVec2( origin.x + size.x * 0.5f + ( wu - vw.cu ) * vw.scale,
			origin.y + size.y * 0.5f - ( wv - vw.cv ) * vw.scale );
	};
	auto toWorld = [&]( ImVec2 sp, float &wu, float &wv ) {
		wu = vw.cu + ( sp.x - origin.x - size.x * 0.5f ) / vw.scale;
		wv = vw.cv - ( sp.y - origin.y - size.y * 0.5f ) / vw.scale;
	};

	dl->AddRectFilled( origin, ImVec2( origin.x + size.x, origin.y + size.y ), IM_COL32( 24, 24, 28, 255 ) );
	dl->AddText( ImVec2( origin.x + 6, origin.y + 4 ), IM_COL32( 160, 170, 190, 255 ), kViewTitles[idx] );

	float u0, v1, u1, v0;
	toWorld( origin, u0, v1 );
	toWorld( ImVec2( origin.x + size.x, origin.y + size.y ), u1, v0 );
	const float step = 64.0f;
	for ( float gu = std::floor( u0 / step ) * step; gu <= u1; gu += step ) {
		ImU32 col = ( std::fmod( gu, 256.0f ) == 0.0f ) ? IM_COL32( 70, 70, 80, 255 ) : IM_COL32( 44, 44, 52, 255 );
		dl->AddLine( toScreen( gu, v0 ), toScreen( gu, v1 ), col );
	}
	for ( float gv = std::floor( v0 / step ) * step; gv <= v1; gv += step ) {
		ImU32 col = ( std::fmod( gv, 256.0f ) == 0.0f ) ? IM_COL32( 70, 70, 80, 255 ) : IM_COL32( 44, 44, 52, 255 );
		dl->AddLine( toScreen( u0, gv ), toScreen( u1, gv ), col );
	}
	{
		ImVec2 a = toScreen( u0, 0 ), b = toScreen( u1, 0 );
		dl->AddLine( a, b, IM_COL32( 90, 60, 60, 255 ) );
		a = toScreen( 0, v0 ); b = toScreen( 0, v1 );
		dl->AddLine( a, b, IM_COL32( 60, 90, 60, 255 ) );
	}

	for ( size_t i = 0; i < st.doc.brushes.size(); i++ ) {
		const Brush &b = st.doc.brushes[i];
		ImVec2 p0 = toScreen( AxisOf( b.mn, U ), AxisOf( b.mx, V ) );
		ImVec2 p1 = toScreen( AxisOf( b.mx, U ), AxisOf( b.mn, V ) );
		bool sel = ( (int)i == st.selBrush );
		dl->AddRectFilled( p0, p1, ColorForTexture( b.texture ) );
		dl->AddRect( p0, p1, sel ? IM_COL32( 255, 170, 40, 255 ) : IM_COL32( 10, 10, 10, 160 ), 0.0f, 0, sel ? 2.0f : 1.0f );
		if ( sel ) {
			const float hs = 5.0f;
			const ImVec2 corners[4] = { p0, ImVec2( p1.x, p0.y ), ImVec2( p0.x, p1.y ), p1 };
			for ( const ImVec2 &c : corners ) {
				dl->AddRectFilled( ImVec2( c.x - hs, c.y - hs ), ImVec2( c.x + hs, c.y + hs ), IM_COL32( 255, 170, 40, 255 ) );
			}
		}
	}
	for ( size_t i = 0; i < st.doc.entities.size(); i++ ) {
		const Entity &e = st.doc.entities[i];
		ImVec2 p = toScreen( AxisOf( e.origin, U ), AxisOf( e.origin, V ) );
		bool sel = ( (int)i == st.selEntity );
		dl->AddCircleFilled( p, 5.0f, sel ? IM_COL32( 255, 170, 40, 255 ) : IM_COL32( 80, 200, 255, 255 ) );
		dl->AddText( ImVec2( p.x + 7, p.y - 6 ), IM_COL32( 200, 220, 255, 255 ), e.classname.c_str() );
	}
	dl->PopClipRect();

	ImGui::InvisibleButton( kViewTitles[idx], size );
	bool hovered = ImGui::IsItemHovered();
	ImVec2 mouse = ImGui::GetIO().MousePos;
	float mu, mv;
	toWorld( mouse, mu, mv );
	const ImGuiIO &io = ImGui::GetIO();
	auto snap8 = [&]( float v ) { return st.settings.snap ? std::round( v / 8.0f ) * 8.0f : v; };

	if ( hovered && io.MouseWheel != 0.0f ) {
		float oldScale = vw.scale;
		vw.scale = std::max( 0.02f, std::min( 4.0f, vw.scale * ( io.MouseWheel > 0 ? 1.15f : 0.87f ) ) );
		float ratio = oldScale / vw.scale;
		vw.cu = mu - ( mu - vw.cu ) * ratio;
		vw.cv = mv - ( mv - vw.cv ) * ratio;
	}

	auto hitTest = [&]( int &hitBrush, int &hitEntity ) {
		hitBrush = -1;
		hitEntity = -1;
		for ( int i = (int)st.doc.entities.size() - 1; i >= 0; i-- ) {
			ImVec2 p = toScreen( AxisOf( st.doc.entities[i].origin, U ), AxisOf( st.doc.entities[i].origin, V ) );
			if ( std::hypot( mouse.x - p.x, mouse.y - p.y ) < 8 ) {
				hitEntity = i;
				return;
			}
		}
		for ( int i = (int)st.doc.brushes.size() - 1; i >= 0; i-- ) {
			const Brush &b = st.doc.brushes[i];
			if ( mu >= AxisOf( b.mn, U ) && mu <= AxisOf( b.mx, U ) && mv >= AxisOf( b.mn, V ) && mv <= AxisOf( b.mx, V ) ) {
				hitBrush = i;
				return;
			}
		}
	};

	if ( hovered && ImGui::IsMouseClicked( ImGuiMouseButton_Left ) ) {
		vw.resizing = -1;
		if ( st.selBrush >= 0 && st.selBrush < (int)st.doc.brushes.size() ) {
			const Brush &b = st.doc.brushes[st.selBrush];
			const ImVec2 cs[4] = {
				toScreen( AxisOf( b.mn, U ), AxisOf( b.mx, V ) ),
				toScreen( AxisOf( b.mx, U ), AxisOf( b.mx, V ) ),
				toScreen( AxisOf( b.mn, U ), AxisOf( b.mn, V ) ),
				toScreen( AxisOf( b.mx, U ), AxisOf( b.mn, V ) )
			};
			for ( int c = 0; c < 4; c++ ) {
				if ( std::abs( mouse.x - cs[c].x ) < 7 && std::abs( mouse.y - cs[c].y ) < 7 ) {
					vw.resizing = c;
					break;
				}
			}
		}
		if ( vw.resizing < 0 ) {
			int hb, he;
			hitTest( hb, he );
			if ( he >= 0 ) {
				st.selEntity = he;
				st.selBrush = -1;
			} else if ( hb >= 0 ) {
				st.selBrush = hb;
				st.selEntity = -1;
			} else {
				st.selBrush = -1;
				st.selEntity = -1;
			}
		}
		vw.dragging = true;
		vw.grabU = mu;
		vw.grabV = mv;
		if ( st.selBrush >= 0 ) {
			const Brush &b = st.doc.brushes[st.selBrush];
			vw.startMnU = AxisOf( b.mn, U );
			vw.startMxU = AxisOf( b.mx, U );
			vw.startMnV = AxisOf( b.mn, V );
			vw.startMxV = AxisOf( b.mx, V );
		} else if ( st.selEntity >= 0 ) {
			const Entity &e = st.doc.entities[st.selEntity];
			vw.startMnU = AxisOf( e.origin, U );
			vw.startMnV = AxisOf( e.origin, V );
		}
	}

	if ( hovered && ImGui::IsMouseClicked( ImGuiMouseButton_Right ) ) {
		int hb, he;
		hitTest( hb, he );
		if ( hb >= 0 || he >= 0 ) {
			if ( he >= 0 ) {
				st.selEntity = he;
				st.selBrush = -1;
			} else {
				st.selBrush = hb;
				st.selEntity = -1;
			}
			st.ctxBrush = hb;
			st.ctxEntity = he;
			st.ctxView = idx;
			ImGui::OpenPopup( "##ctx" );
		} else {
			vw.panning = true;
			vw.lastMx = mouse.x;
			vw.lastMy = mouse.y;
		}
	}
	if ( hovered && ImGui::IsMouseClicked( ImGuiMouseButton_Middle ) ) {
		vw.panning = true;
		vw.lastMx = mouse.x;
		vw.lastMy = mouse.y;
	}

	if ( vw.dragging && ImGui::IsMouseDown( ImGuiMouseButton_Left ) ) {
		if ( vw.resizing >= 0 && st.selBrush >= 0 ) {
			Brush &b = st.doc.brushes[st.selBrush];
			float &mnU = AxisOf( b.mn, U );
			float &mxU = AxisOf( b.mx, U );
			float &mnV = AxisOf( b.mn, V );
			float &mxV = AxisOf( b.mx, V );
			if ( vw.resizing == 0 ) { mnU = snap8( mu ); mxV = snap8( mv ); }
			if ( vw.resizing == 1 ) { mxU = snap8( mu ); mxV = snap8( mv ); }
			if ( vw.resizing == 2 ) { mnU = snap8( mu ); mnV = snap8( mv ); }
			if ( vw.resizing == 3 ) { mxU = snap8( mu ); mnV = snap8( mv ); }
			if ( mxU < mnU ) std::swap( mxU, mnU );
			if ( mxV < mnV ) std::swap( mxV, mnV );
		} else if ( st.selBrush >= 0 ) {
			// snapped delta from the grab point: no jump on grab, grab
			// offset preserved (object stays under the cursor)
			Brush &b = st.doc.brushes[st.selBrush];
			float su = snap8( mu - vw.grabU );
			float sv = snap8( mv - vw.grabV );
			AxisOf( b.mn, U ) = vw.startMnU + su;
			AxisOf( b.mx, U ) = vw.startMxU + su;
			AxisOf( b.mn, V ) = vw.startMnV + sv;
			AxisOf( b.mx, V ) = vw.startMxV + sv;
		} else if ( st.selEntity >= 0 ) {
			Entity &e = st.doc.entities[st.selEntity];
			AxisOf( e.origin, U ) = vw.startMnU + snap8( mu - vw.grabU );
			AxisOf( e.origin, V ) = vw.startMnV + snap8( mv - vw.grabV );
		}

	}
	if ( ImGui::IsMouseReleased( ImGuiMouseButton_Left ) ) {
		vw.dragging = false;
		vw.resizing = -1;
	}

	if ( vw.panning && ( ImGui::IsMouseDown( ImGuiMouseButton_Middle ) || ImGui::IsMouseDown( ImGuiMouseButton_Right ) ) ) {
		vw.cu -= ( mouse.x - vw.lastMx ) / vw.scale;
		vw.cv += ( mouse.y - vw.lastMy ) / vw.scale;
		vw.lastMx = mouse.x;
		vw.lastMy = mouse.y;
	}
	if ( ImGui::IsMouseReleased( ImGuiMouseButton_Middle ) || ImGui::IsMouseReleased( ImGuiMouseButton_Right ) ) {
		vw.panning = false;
	}

	DrawContextPopup( st );
	ImGui::EndChild();
}

// ---------- 3D preview ------------------------------------------------------

struct CamBasis { Vec3f right, up, fwd; };
static CamBasis MakeBasis( float yawDeg, float pitchDeg )
{
	const float kPi = 3.14159265358979323846f;
	float yaw = yawDeg * kPi / 180.0f;
	float pitch = pitchDeg * kPi / 180.0f;
	CamBasis b;
	b.fwd = { std::cos( pitch ) * std::cos( yaw ), std::cos( pitch ) * std::sin( yaw ), std::sin( pitch ) };
	Vec3f worldUp{ 0, 0, 1 };
	b.right = { b.fwd.y * worldUp.z - b.fwd.z * worldUp.y, b.fwd.z * worldUp.x - b.fwd.x * worldUp.z, b.fwd.x * worldUp.y - b.fwd.y * worldUp.x };
	float rl = std::sqrt( b.right.x * b.right.x + b.right.y * b.right.y + b.right.z * b.right.z );
	if ( rl > 1e-6f ) { b.right.x /= rl; b.right.y /= rl; b.right.z /= rl; }
	b.up = { b.right.y * b.fwd.z - b.right.z * b.fwd.y, b.right.z * b.fwd.x - b.right.x * b.fwd.z, b.right.x * b.fwd.y - b.right.y * b.fwd.x };
	return b;
}

static GLuint g_previewShader = 0, g_previewVAO = 0, g_previewVBO = 0;

static void DrawPreview3D( EditorState &st )
{
	ImGui::BeginChild( "Preview3D", ImVec2( 0, 0 ), true, ImGuiWindowFlags_NoScrollbar );
	ImVec2 origin = ImGui::GetCursorScreenPos();
	ImVec2 size = ImGui::GetContentRegionAvail();
	ImDrawList *dl = ImGui::GetWindowDrawList();

	// record the pane rect; the actual GL pass runs after ImGui::Render()
	// (see RenderPreviewGL) so it lands in the depth buffer under the UI
	st.previewX = origin.x;
	st.previewY = origin.y;
	st.previewW = size.x;
	st.previewH = size.y;
	st.previewValid = size.x >= 8 && size.y >= 8;

	// NOTE: no background rect here - the GL pass (after ImGui::Render)
	// clears this pane with the depth buffer; an opaque UI rect would
	// paint over the rendered geometry

	// entity markers (drawn in the UI pass, on top of the GL pass)
	st.previewMarkers.clear();
	if ( st.previewValid ) {
		CamBasis bas = MakeBasis( st.camYaw, st.camPitch );
		Vec3f camPos{ st.camTarget.x - bas.fwd.x * st.camDist, st.camTarget.y - bas.fwd.y * st.camDist, st.camTarget.z - bas.fwd.z * st.camDist };
		float focal = ( size.y * 0.5f ) / std::tan( 30.0f * 3.14159265358979323846f / 180.0f );
		for ( const Entity &e : st.doc.entities ) {
			Vec3f rel{ e.origin.x - camPos.x, e.origin.y - camPos.y, e.origin.z - camPos.z };
			float cz = rel.x * bas.fwd.x + rel.y * bas.fwd.y + rel.z * bas.fwd.z;
			if ( cz < 1.0f ) {
				continue;
			}
			float cx = rel.x * bas.right.x + rel.y * bas.right.y + rel.z * bas.right.z;
			float cy = rel.x * bas.up.x + rel.y * bas.up.y + rel.z * bas.up.z;
			st.previewMarkers.push_back( ImVec2( origin.x + size.x * 0.5f + cx * focal / cz,
				origin.y + size.y * 0.5f - cy * focal / cz ) );
		}
	}

	ImGui::InvisibleButton( "preview", size );
	if ( ImGui::IsItemHovered() ) {
		const ImGuiIO &io = ImGui::GetIO();
		if ( io.MouseWheel != 0.0f ) {
			st.camDist = std::max( 100.0f, std::min( 8000.0f, st.camDist * ( io.MouseWheel > 0 ? 0.9f : 1.11f ) ) );
		}
		if ( ImGui::IsMouseDown( ImGuiMouseButton_Left ) ) {
			st.camYaw -= io.MouseDelta.x * 0.4f;
			st.camPitch = std::max( -80.0f, std::min( 80.0f, st.camPitch - io.MouseDelta.y * 0.4f ) );
		}
	}

	// markers over the (invisible-button) pane
	for ( const ImVec2 &m : st.previewMarkers ) {
		dl->AddCircleFilled( m, 4.0f, IM_COL32( 80, 200, 255, 255 ) );
	}

	ImGui::EndChild();
}

// ---------- OpenGL preview pass (depth buffer) ----------

static size_t g_previewVBOCapacity = 0;

static bool InitPreviewGL()
{
	if ( g_previewShader ) {
		return true;
	}
	const char *vs =
		"#version 330 core\n"
		"layout(location = 0) in vec3 inPos;\n"
		"layout(location = 1) in vec3 inColor;\n"
		"uniform mat4 uMVP;\n"
		"out vec3 vColor;\n"
		"void main() { vColor = inColor; gl_Position = uMVP * vec4(inPos, 1.0); }\n";
	const char *fs =
		"#version 330 core\n"
		"in vec3 vColor;\n"
		"out vec4 outColor;\n"
		"void main() { outColor = vec4(vColor, 1.0); }\n";
	auto compile = []( GLenum type, const char *src ) -> GLuint {
		GLuint sh = glCreateShader( type );
		glShaderSource( sh, 1, &src, nullptr );
		glCompileShader( sh );
		GLint ok = 0;
		glGetShaderiv( sh, GL_COMPILE_STATUS, &ok );
		if ( !ok ) {
			char buf[1024];
			glGetShaderInfoLog( sh, sizeof( buf ), nullptr, buf );
			fprintf( stderr, "preview shader error: %s\n", buf );
		}
		return sh;
	};
	GLuint vsh = compile( GL_VERTEX_SHADER, vs );
	GLuint fsh = compile( GL_FRAGMENT_SHADER, fs );
	g_previewShader = glCreateProgram();
	glAttachShader( g_previewShader, vsh );
	glAttachShader( g_previewShader, fsh );
	glLinkProgram( g_previewShader );
	GLint ok = 0;
	glGetProgramiv( g_previewShader, GL_LINK_STATUS, &ok );
	if ( !ok ) {
		char buf[1024];
		glGetProgramInfoLog( g_previewShader, sizeof( buf ), nullptr, buf );
		fprintf( stderr, "preview program link error: %s\n", buf );
		g_previewShader = 0;
		return false;
	}
	pfn_glDepthFunc = (PFNGLDEPTHFUNCPROC)(void *)SDL_GL_GetProcAddress( "glDepthFunc" );
	pfn_glClearDepth = (PFNGLCLEARDEPTHPROC)(void *)SDL_GL_GetProcAddress( "glClearDepth" );
	pfn_glDrawArrays = (PFNGLDRAWARRAYSPROC)(void *)SDL_GL_GetProcAddress( "glDrawArrays" );
	if ( !pfn_glDepthFunc || !pfn_glClearDepth || !pfn_glDrawArrays ) {
		fprintf( stderr, "preview: failed to load required GL functions\n" );
		return false;
	}
	glGenVertexArrays( 1, &g_previewVAO );
	glGenBuffers( 1, &g_previewVBO );
	glBindVertexArray( g_previewVAO );
	glBindBuffer( GL_ARRAY_BUFFER, g_previewVBO );
	glEnableVertexAttribArray( 0 );
	glVertexAttribPointer( 0, 3, GL_FLOAT, GL_FALSE, 6 * sizeof( float ), (const void *)(uintptr_t)0 );
	glEnableVertexAttribArray( 1 );
	glVertexAttribPointer( 1, 3, GL_FLOAT, GL_FALSE, 6 * sizeof( float ), (const void *)(uintptr_t)( 3 * sizeof( float ) ) );
	glBindVertexArray( 0 );
	return true;
}

static void RenderPreviewGL( EditorState &st )
{
	if ( !st.previewValid || st.previewW < 8 || st.previewH < 8 ) {
		return;
	}
	if ( !InitPreviewGL() ) {
		return;
	}
	const float dispH = ImGui::GetIO().DisplaySize.y;

	CamBasis bas = MakeBasis( st.camYaw, st.camPitch );
	Vec3f camPos{ st.camTarget.x - bas.fwd.x * st.camDist, st.camTarget.y - bas.fwd.y * st.camDist, st.camTarget.z - bas.fwd.z * st.camDist };

	// build vertex array (position+color per vertex, two triangles per face)
	static std::vector<float> verts;
	verts.clear();
	Vec3f lightDir{ -0.4f, -0.3f, 0.85f };
	for ( size_t bi = 0; bi < st.doc.brushes.size(); bi++ ) {
		const Brush &b = st.doc.brushes[bi];
		Vec3f c[8] = {
			{ b.mn.x, b.mn.y, b.mn.z }, { b.mx.x, b.mn.y, b.mn.z }, { b.mx.x, b.mx.y, b.mn.z }, { b.mn.x, b.mx.y, b.mn.z },
			{ b.mn.x, b.mn.y, b.mx.z }, { b.mx.x, b.mn.y, b.mx.z }, { b.mx.x, b.mx.y, b.mx.z }, { b.mn.x, b.mx.y, b.mx.z }
		};
		static const int fidx[6][4] = { { 4,5,6,7 }, { 0,1,2,3 }, { 1,2,6,5 }, { 0,3,7,4 }, { 3,2,6,7 }, { 0,1,5,4 } };
		static const Vec3f fnorm[6] = { {0,0,1}, {0,0,-1}, {1,0,0}, {-1,0,0}, {0,1,0}, {0,-1,0} };
		ImU32 base = ColorForTexture( b.texture );
		float br = ( ( base >> 0 ) & 255 ) / 255.0f, bg = ( ( base >> 8 ) & 255 ) / 255.0f, bb = ( ( base >> 16 ) & 255 ) / 255.0f;
		if ( (int)bi == st.selBrush ) { br = 1.0f; bg = 0.59f; bb = 0.24f; }
		for ( int f = 0; f < 6; f++ ) {
			Vec3f fc{ 0, 0, 0 };
			for ( int k = 0; k < 4; k++ ) {
				fc.x += c[fidx[f][k]].x; fc.y += c[fidx[f][k]].y; fc.z += c[fidx[f][k]].z;
			}
			fc.x *= 0.25f; fc.y *= 0.25f; fc.z *= 0.25f;
			if ( fnorm[f].x * ( camPos.x - fc.x ) + fnorm[f].y * ( camPos.y - fc.y ) + fnorm[f].z * ( camPos.z - fc.z ) <= 0 ) {
				continue;
			}
			float ndl = std::max( 0.0f, fnorm[f].x * lightDir.x + fnorm[f].y * lightDir.y + fnorm[f].z * lightDir.z );
			float shade = 0.35f + 0.65f * ndl;
			float col[3] = { br * shade, bg * shade, bb * shade };
			const int tri[6] = { fidx[f][0], fidx[f][1], fidx[f][2], fidx[f][0], fidx[f][2], fidx[f][3] };
			for ( int k = 0; k < 6; k++ ) {
				const Vec3f &v = c[tri[k]];
				verts.push_back( v.x ); verts.push_back( v.y ); verts.push_back( v.z );
				verts.push_back( col[0] ); verts.push_back( col[1] ); verts.push_back( col[2] );
			}
		}
	}
	if ( verts.empty() ) {
		return;
	}

	// view matrix (column-major): rows are right/up/-fwd
	float view[16];
	view[0] = bas.right.x; view[1] = bas.up.x; view[2] = -bas.fwd.x; view[3] = 0;
	view[4] = bas.right.y; view[5] = bas.up.y; view[6] = -bas.fwd.y; view[7] = 0;
	view[8] = bas.right.z; view[9] = bas.up.z; view[10] = -bas.fwd.z; view[11] = 0;
	view[12] = -( bas.right.x * camPos.x + bas.right.y * camPos.y + bas.right.z * camPos.z );
	view[13] = -( bas.up.x * camPos.x + bas.up.y * camPos.y + bas.up.z * camPos.z );
	view[14] = bas.fwd.x * camPos.x + bas.fwd.y * camPos.y + bas.fwd.z * camPos.z;
	view[15] = 1.0f;
	// perspective projection (60 deg vertical fov, near 1, far 20000)
	float aspect = ( st.previewH > 0 ) ? ( st.previewW / st.previewH ) : 1.0f;
	float tang = std::tan( 30.0f * 3.14159265358979323846f / 180.0f );
	float proj[16] = { 0 };
	proj[0] = 1.0f / ( tang * aspect );
	proj[5] = 1.0f / tang;
	proj[10] = ( 20000.0f + 1.0f ) / ( 1.0f - 20000.0f );
	proj[11] = -1.0f;
	proj[14] = ( 2.0f * 20000.0f * 1.0f ) / ( 1.0f - 20000.0f );
	float mvp[16] = { 0 };
	for ( int col = 0; col < 4; col++ ) {
		for ( int row = 0; row < 4; row++ ) {
			float s = 0;
			for ( int k = 0; k < 4; k++ ) {
				s += proj[k * 4 + row] * view[col * 4 + k];
			}
			mvp[col * 4 + row] = s;
		}
	}

	int vx = (int)st.previewX;
	int vy = (int)( dispH - st.previewY - st.previewH );
	int vw = (int)st.previewW;
	int vh = (int)st.previewH;

	glBindVertexArray( g_previewVAO );
	glBindBuffer( GL_ARRAY_BUFFER, g_previewVBO );
	size_t needBytes = verts.size() * sizeof( float );
	if ( needBytes > g_previewVBOCapacity ) {
		g_previewVBOCapacity = needBytes * 2;
		glBufferData( GL_ARRAY_BUFFER, (GLsizeiptr)g_previewVBOCapacity, nullptr, GL_DYNAMIC_DRAW );
	}
	glBufferSubData( GL_ARRAY_BUFFER, 0, (GLsizeiptr)needBytes, verts.data() );

	glEnable( GL_SCISSOR_TEST );
	glScissor( vx, vy, vw, vh );
	glViewport( vx, vy, vw, vh );
	glClearColor( 16.0f / 255.0f, 16.0f / 255.0f, 20.0f / 255.0f, 1.0f );
	pfn_glClearDepth( 1.0 );
	glClear( GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT );
	glEnable( GL_DEPTH_TEST );
	pfn_glDepthFunc( GL_LESS );
	glDisable( GL_CULL_FACE );
	glUseProgram( g_previewShader );
	glUniformMatrix4fv( glGetUniformLocation( g_previewShader, "uMVP" ), 1, GL_FALSE, mvp );
	pfn_glDrawArrays( GL_TRIANGLES, 0, (GLsizei)verts.size() / 6 );
	glUseProgram( 0 );
	glDisable( GL_SCISSOR_TEST );
	glBindBuffer( GL_ARRAY_BUFFER, 0 );
	glBindVertexArray( 0 );
	glDisable( GL_DEPTH_TEST );
}

// ---------- properties ------------------------------------------------------

static void KvEditor( std::map<std::string, std::string> &kv, EditorState &st )
{
	std::string toErase;
	for ( auto &e : kv ) {
		ImGui::PushID( &e );
		char buf[256];
		snprintf( buf, sizeof( buf ), "%s", e.second.c_str() );
		ImGui::Text( "%s", e.first.c_str() );
		ImGui::SameLine( 160 );
		ImGui::SetNextItemWidth( 150 );
		if ( ImGui::InputText( "##v", buf, sizeof( buf ) ) ) {
			e.second = buf;
		}
		ImGui::SameLine();
		if ( ImGui::SmallButton( "x" ) ) {
			toErase = e.first;
		}
		ImGui::PopID();
	}
	if ( !toErase.empty() ) {
		kv.erase( toErase );
	}
	ImGui::SetNextItemWidth( 110 );
	ImGui::InputTextWithHint( "##nk", "key", st.newKeyBuf, sizeof( st.newKeyBuf ) );
	ImGui::SameLine();
	ImGui::SetNextItemWidth( 150 );
	ImGui::InputTextWithHint( "##nv", "value", st.newValBuf, sizeof( st.newValBuf ) );
	ImGui::SameLine();
	if ( ImGui::SmallButton( "Add KV" ) && st.newKeyBuf[0] ) {
		kv[st.newKeyBuf] = st.newValBuf;
		st.newKeyBuf[0] = 0;
		st.newValBuf[0] = 0;
	}
}

static void DrawProperties( EditorState &st )
{
	ImGui::BeginChild( "Properties", ImVec2( 0, 0 ), true );
	if ( st.selBrush >= 0 && st.selBrush < (int)st.doc.brushes.size() ) {
		Brush &b = st.doc.brushes[st.selBrush];
		ImGui::Text( "Brush #%d", st.selBrush );
		ImGui::DragFloat3( "min", &b.mn.x, 1.0f );
		ImGui::DragFloat3( "max", &b.mx.x, 1.0f );
		ImGui::Text( "size: %.0f x %.0f x %.0f", b.mx.x - b.mn.x, b.mx.y - b.mn.y, b.mx.z - b.mn.z );
		static char texBuf[128];
		snprintf( texBuf, sizeof( texBuf ), "%s", b.texture.c_str() );
		if ( ImGui::InputTextWithHint( "texture", "custom/floor01", texBuf, sizeof( texBuf ) ) ) {
			b.texture = texBuf;
		}
		if ( ImGui::BeginCombo( "preset", "" ) ) {
			for ( int i = 0; kTexturePresets[i]; i++ ) {
				if ( ImGui::Selectable( kTexturePresets[i] ) ) {
					b.texture = kTexturePresets[i];
				}
			}
			ImGui::EndCombo();
		}
		static char cnBuf[128];
		snprintf( cnBuf, sizeof( cnBuf ), "%s", b.classname.c_str() );
		ImGui::Text( "brush entity classname (empty = world):" );
		if ( ImGui::InputText( "##cn", cnBuf, sizeof( cnBuf ) ) ) {
			b.classname = cnBuf;
		}
		if ( !b.classname.empty() ) {
			ImGui::Text( "entity keys:" );
			KvEditor( b.kv, st );
		}
	} else if ( st.selEntity >= 0 && st.selEntity < (int)st.doc.entities.size() ) {
		Entity &e = st.doc.entities[st.selEntity];
		ImGui::Text( "Entity #%d", st.selEntity );
		static char cnBuf2[128];
		snprintf( cnBuf2, sizeof( cnBuf2 ), "%s", e.classname.c_str() );
		if ( ImGui::InputText( "classname", cnBuf2, sizeof( cnBuf2 ) ) ) {
			e.classname = cnBuf2;
		}
		if ( ImGui::BeginCombo( "preset", "" ) ) {
			for ( int i = 0; kEntityPresets[i]; i++ ) {
				if ( ImGui::Selectable( kEntityPresets[i] ) ) {
					e.classname = kEntityPresets[i];
				}
			}
			ImGui::EndCombo();
		}
		ImGui::DragFloat3( "origin", &e.origin.x, 1.0f );
		ImGui::Text( "keys:" );
		KvEditor( e.kv, st );
	} else {
		ImGui::Text( "Nothing selected" );
		ImGui::Text( "brushes: %zu  entities: %zu", st.doc.brushes.size(), st.doc.entities.size() );
	}
	ImGui::Separator();
	if ( ImGui::Button( "Delete selection" ) ) {
		if ( st.selBrush >= 0 ) {
			st.doc.brushes.erase( st.doc.brushes.begin() + st.selBrush );
			st.selBrush = -1;
		} else if ( st.selEntity >= 0 ) {
			st.doc.entities.erase( st.doc.entities.begin() + st.selEntity );
			st.selEntity = -1;
		}
	}
	ImGui::SameLine();
	if ( ImGui::Button( "Duplicate" ) ) {
		if ( st.selBrush >= 0 ) {
			Brush b = st.doc.brushes[st.selBrush];
			b.mn.x += 64; b.mx.x += 64; b.mn.y += 64; b.mx.y += 64;
			st.doc.brushes.push_back( b );
			st.selBrush = (int)st.doc.brushes.size() - 1;
		} else if ( st.selEntity >= 0 ) {
			Entity e = st.doc.entities[st.selEntity];
			e.origin.x += 64; e.origin.y += 64;
			st.doc.entities.push_back( e );
			st.selEntity = (int)st.doc.entities.size() - 1;
		}
	}
	ImGui::EndChild();
}

// ---------- app -------------------------------------------------------------

static void AddBrushCmd( EditorState &st )
{
	Brush b;
	b.mn = { st.views[0].cu - 128, st.views[0].cv - 128, 0 };
	b.mx = { st.views[0].cu + 128, st.views[0].cv + 128, 256 };
	b.texture = "custom/floor01";
	st.doc.brushes.push_back( b );
	st.selBrush = (int)st.doc.brushes.size() - 1;
	st.selEntity = -1;
}

static void DeleteSelection( EditorState &st )
{
	if ( st.selBrush >= 0 ) {
		st.doc.brushes.erase( st.doc.brushes.begin() + st.selBrush );
		st.selBrush = -1;
	} else if ( st.selEntity >= 0 ) {
		st.doc.entities.erase( st.doc.entities.begin() + st.selEntity );
		st.selEntity = -1;
	}
}

static void DuplicateSelection( EditorState &st )
{
	if ( st.selBrush >= 0 ) {
		Brush b = st.doc.brushes[st.selBrush];
		b.mn.x += 64; b.mx.x += 64; b.mn.y += 64; b.mx.y += 64;
		st.doc.brushes.push_back( b );
		st.selBrush = (int)st.doc.brushes.size() - 1;
	} else if ( st.selEntity >= 0 ) {
		Entity e = st.doc.entities[st.selEntity];
		e.origin.x += 64; e.origin.y += 64;
		st.doc.entities.push_back( e );
		st.selEntity = (int)st.doc.entities.size() - 1;
	}
}

static bool SaveDoc( EditorState &st )
{
	std::string path = st.doc.filePath;
	if ( path.empty() ) {
		path = ( fs::path( ExpandHome( st.settings.gameDir ) ) / "maps" / ( st.doc.name + ".map" ) ).string();
	}
	std::error_code ec;
	fs::create_directories( fs::path( path ).parent_path(), ec );
	std::string err;
	if ( !SaveMapFile( st.doc, path, err ) ) {
		LogLine( st, "error: " + err );
		return false;
	}
	st.doc.filePath = path;
	snprintf( st.pathBuf, sizeof( st.pathBuf ), "%s", path.c_str() );
	LogLine( st, "saved " + path );
	return true;
}

static void stagesMenuItem( EditorState &st, const char *label, int stages )
{
	if ( ImGui::MenuItem( label ) ) {
		CompileStages( st.doc, st.settings, st.exeDir, stages, st.log );
		SaveSettings( st.settings );
	}
}

int main( int argc, char **argv )
{
	std::vector<std::string> args( argv, argv + argc );
	Settings settings;
	LoadSettings( settings );
	std::string exeDir = DirNameOf( args.empty() ? std::string( "leveleditor" ) : args[0] );

	// CLI modes (no GUI)
	if ( argc >= 3 && std::string( argv[1] ) == "--generate-demo" ) {
		std::string err;
		std::string gameDir = fs::absolute( ExpandHome( argv[2] ) ).string();
		if ( !GenerateDemoFiles( gameDir, err, nullptr ) ) {
			fprintf( stderr, "error: %s\n", err.c_str() );
			return 1;
		}
		printf( "demo level generated in %s/maps/demo.map\n", gameDir.c_str() );
		return 0;
	}
	if ( argc >= 4 && std::string( argv[1] ) == "--compile" ) {
		MapDoc doc;
		std::string err;
		if ( !LoadMapFile( doc, argv[2], err ) ) {
			fprintf( stderr, "error: %s\n", err.c_str() );
			return 1;
		}
		settings.gameDir = argv[3];
		if ( argc >= 5 ) settings.q3map2Path = argv[4];
		if ( argc >= 6 ) settings.bspcPath = argv[5];
		std::vector<std::string> log;
		bool ok = CompileMap( doc, settings, exeDir, true, log );
		for ( const std::string &l : log ) printf( "%s\n", l.c_str() );
		return ok ? 0 : 1;
	}

	if ( SDL_Init( SDL_INIT_VIDEO ) != 0 ) {
		fprintf( stderr, "SDL init failed: %s\n", SDL_GetError() );
		return 1;
	}
	SDL_GL_SetAttribute( SDL_GL_CONTEXT_MAJOR_VERSION, 3 );
	SDL_GL_SetAttribute( SDL_GL_CONTEXT_MINOR_VERSION, 3 );
	SDL_GL_SetAttribute( SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE );
	SDL_GL_SetAttribute( SDL_GL_RED_SIZE, 8 );
	SDL_GL_SetAttribute( SDL_GL_GREEN_SIZE, 8 );
	SDL_GL_SetAttribute( SDL_GL_BLUE_SIZE, 8 );
	SDL_GL_SetAttribute( SDL_GL_ALPHA_SIZE, 8 );
	SDL_GL_SetAttribute( SDL_GL_DEPTH_SIZE, 24 );
	SDL_GL_SetAttribute( SDL_GL_DOUBLEBUFFER, 1 );
	SDL_Window *window = SDL_CreateWindow( "qbae level editor", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
		1280, 800, SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_OPENGL );
	if ( !window ) {
		fprintf( stderr, "window failed: %s\n", SDL_GetError() );
		return 1;
	}
	SDL_GLContext glContext = SDL_GL_CreateContext( window );
	if ( !glContext ) {
		fprintf( stderr, "GL context failed: %s\n", SDL_GetError() );
		return 1;
	}
	SDL_GL_SetSwapInterval( 1 );
	if ( imgl3wInit2( (GL3WGetProcAddressProc)SDL_GL_GetProcAddress ) != 0 || !imgl3wIsSupported( 3, 3 ) ) {
		fprintf( stderr, "OpenGL 3.3 not supported\n" );
		return 1;
	}
	IMGUI_CHECKVERSION();
	ImGui::CreateContext();
	ImGui::StyleColorsDark();
	ImGui_ImplSDL2_InitForOpenGL( window, glContext );
	ImGui_ImplOpenGL3_Init( "#version 330 core" );

	EditorState st;
	st.settings = settings;
	st.exeDir = exeDir;
	st.doc = MakeDemoMap();
	snprintf( st.pathBuf, sizeof( st.pathBuf ), "%s",
		( fs::path( ExpandHome( st.settings.gameDir ) ) / "maps" / "demo.map" ).string().c_str() );
	LogLine( st, "qbae level editor - workflow: edit -> Save -> Compile -> Launch in Game" );

	bool running = true;
	while ( running ) {
		SDL_Event ev;
		while ( SDL_PollEvent( &ev ) ) {
			ImGui_ImplSDL2_ProcessEvent( &ev );
			if ( ev.type == SDL_QUIT ) running = false;
		}
		ImGui_ImplOpenGL3_NewFrame();
		ImGui_ImplSDL2_NewFrame();
		ImGui::NewFrame();

		// menu bar
		float menuBarH = 0.0f;
		if ( ImGui::BeginMainMenuBar() ) {
			menuBarH = ImGui::GetWindowHeight();
			if ( ImGui::BeginMenu( "File" ) ) {
				if ( ImGui::MenuItem( "New Empty" ) ) {
					st.doc = MapDoc();
					st.selBrush = st.selEntity = -1;
				}
				if ( ImGui::MenuItem( "New Demo Level" ) ) {
					st.doc = MakeDemoMap();
					st.selBrush = st.selEntity = -1;
					LogLine( st, "new demo level loaded" );
				}
				if ( ImGui::MenuItem( "Open Map (from path field)" ) ) {
					MapDoc nd;
					std::string err;
					if ( LoadMapFile( nd, st.pathBuf, err ) ) {
						st.doc = nd;
						st.selBrush = st.selEntity = -1;
						LogLine( st, "opened " + std::string( st.pathBuf ) );
					} else {
						LogLine( st, "error: " + err );
					}
				}
				if ( ImGui::MenuItem( "Save Map" ) ) {
					SaveDoc( st );
				}
				if ( ImGui::MenuItem( "Save As (path field)" ) ) {
					st.doc.filePath = st.pathBuf;
					SaveDoc( st );
				}
				ImGui::EndMenu();
			}
			if ( ImGui::BeginMenu( "Edit" ) ) {
				if ( ImGui::MenuItem( "Add Brush" ) ) {
					AddBrushCmd( st );
				}
				if ( ImGui::BeginMenu( "Add Entity" ) ) {
					for ( int i = 0; kEntityPresets[i]; i++ ) {
						if ( ImGui::MenuItem( kEntityPresets[i] ) ) {
							Entity e;
							e.classname = kEntityPresets[i];
							e.origin = { st.views[0].cu, st.views[0].cv, 32 };
							if ( std::string( e.classname ) == "light" ) {
								e.kv["light"] = "300";
								e.kv["_color"] = "1 1 1";
							}
							st.doc.entities.push_back( e );
							st.selEntity = (int)st.doc.entities.size() - 1;
							st.selBrush = -1;
						}
					}
					ImGui::EndMenu();
				}
				if ( ImGui::MenuItem( "Delete Selection" ) ) {
					DeleteSelection( st );
				}
				if ( ImGui::MenuItem( "Duplicate Selection" ) ) {
					DuplicateSelection( st );
				}
				ImGui::EndMenu();
			}
			if ( ImGui::BeginMenu( "Build" ) ) {
				stagesMenuItem(st, "Compile BSP Only", 1);
				stagesMenuItem(st, "Compile VIS Only", 2);
				stagesMenuItem(st, "Compile Light Only", 4);
				stagesMenuItem(st, "Compile AAS Only", 8);
				ImGui::Separator();
				if ( ImGui::MenuItem( "Full Compile" ) ) {
					CompileStages( st.doc, st.settings, st.exeDir, st.settings.compileAas ? 15 : 7, st.log );
					SaveSettings( st.settings );
				}
				if ( ImGui::MenuItem( "Run (Compile + Launch)" ) ) {
					if ( SaveDoc( st ) && CompileStages( st.doc, st.settings, st.exeDir, st.settings.compileAas ? 15 : 7, st.log ) ) {
						LaunchGame( st.settings, st.exeDir, st.doc.name, st.log );
					}
				}
				if ( ImGui::MenuItem( "Launch in Game" ) ) {
					LaunchGame( st.settings, st.exeDir, st.doc.name, st.log );
				}
				ImGui::EndMenu();
			}
			if ( ImGui::BeginMenu( "View" ) ) {
				ImGui::MenuItem( "Snap to 8 units", nullptr, &st.settings.snap );
				if ( ImGui::MenuItem( "Reset Views" ) ) {
					for ( int i = 0; i < 3; i++ ) {
						st.views[i].cu = st.views[i].cv = 0;
						st.views[i].scale = 0.25f;
					}
					st.camYaw = 45.0f; st.camPitch = -30.0f; st.camDist = 1800.0f;
					st.camTarget = { 0, 0, 128 };
				}
				ImGui::EndMenu();
			}
			ImGui::EndMainMenuBar();
		}

		ImGui::PushStyleColor( ImGuiCol_WindowBg, ImVec4( 0, 0, 0, 0 ) );
		ImGui::SetNextWindowPos( ImVec2( 0, menuBarH ) );
		ImGui::SetNextWindowSize( ImVec2( ImGui::GetIO().DisplaySize.x, ImGui::GetIO().DisplaySize.y - menuBarH ) );
		ImGui::Begin( "##main", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove |
			ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings );

		ImVec2 avail = ImGui::GetContentRegionAvail();
		float rightW = 340.0f;
		float bottomH = 150.0f;

		// left: Hammer-style 2x2 viewports (Top/Front/Side/3D)
		ImGui::BeginChild( "LeftPane", ImVec2( avail.x - rightW - 8, avail.y - bottomH - 8 ), false );
		{
			ImVec2 la = ImGui::GetContentRegionAvail();
			{
				ImVec2 half( la.x * 0.5f, la.y * 0.5f );
				DrawOrthoView( st, 0, half );
				ImGui::SameLine();
				DrawOrthoView( st, 1, ImVec2( 0, half.y ) );
				DrawOrthoView( st, 2, half );
				ImGui::SameLine();
				ImGui::BeginChild( "Pane3D", ImVec2( 0, half.y ) );
				DrawPreview3D( st );
				ImGui::EndChild();
			}
		}
		ImGui::EndChild();

		ImGui::SameLine();
		// right column
		ImGui::BeginChild( "RightPane", ImVec2( rightW, avail.y - bottomH - 8 ), false );
		if ( ImGui::BeginTabBar( "RightTabs" ) ) {
			if ( ImGui::BeginTabItem( "Entities" ) ) {
				ImGui::BeginChild( "EntityList", ImVec2( 0, 150 ), true );
				{
					float listW = ImGui::GetContentRegionAvail().x;
					int eraseIdx = -1;
					for ( size_t i = 0; i < st.doc.entities.size(); i++ ) {
						const Entity &e = st.doc.entities[i];
						char label[256];
						snprintf( label, sizeof( label ), "[%d] %s @ %.0f,%.0f,%.0f", (int)i, e.classname.c_str(), e.origin.x, e.origin.y, e.origin.z );
						ImGui::PushID( (int)i );
						if ( ImGui::Selectable( label, (int)i == st.selEntity, 0, ImVec2( listW - 34, 0 ) ) ) {
							st.selEntity = (int)i;
							st.selBrush = -1;
						}
						ImGui::SameLine();
						if ( ImGui::SmallButton( "x" ) ) {
							eraseIdx = (int)i;
						}
						ImGui::PopID();
					}
					if ( eraseIdx >= 0 ) {
						st.doc.entities.erase( st.doc.entities.begin() + eraseIdx );
						if ( st.selEntity == eraseIdx ) {
							st.selEntity = -1;
						} else if ( st.selEntity > eraseIdx ) {
							st.selEntity--;
						}
					}
				}
				ImGui::EndChild();
				ImGui::Text( "%zu entities", st.doc.entities.size() );
				ImGui::Separator();
				ImGui::Text( "Properties:" );
				DrawProperties( st );
				ImGui::EndTabItem();
			}
			if ( ImGui::BeginTabItem( "Map" ) ) {
				ImGui::Text( "File / Map" );
				static char nameBuf[128];
				snprintf( nameBuf, sizeof( nameBuf ), "%s", st.doc.name.c_str() );
				if ( ImGui::InputTextWithHint( "map name", "demo", nameBuf, sizeof( nameBuf ) ) ) {
					st.doc.name = nameBuf;
				}
				ImGui::SetNextItemWidth( -1 );
				ImGui::InputTextWithHint( "##path", "path/to/map.map", st.pathBuf, sizeof( st.pathBuf ) );
				ImGui::TextDisabled( "Use File menu to Open / Save / Save As." );
				ImGui::Separator();
				ImGui::Text( "Build Settings" );
				auto textField = []( const char *label, std::string &val ) {
					char buf[512];
					snprintf( buf, sizeof( buf ), "%s", val.c_str() );
					ImGui::SetNextItemWidth( -1 );
					if ( ImGui::InputTextWithHint( label, label, buf, sizeof( buf ) ) ) {
						val = buf;
					}
				};
				textField( "q3map2 path", st.settings.q3map2Path );
				textField( "bspc path", st.settings.bspcPath );
				textField( "game dir (fs_game parent)", st.settings.gameDir );
				textField( "engine path (blank=auto)", st.settings.enginePath );
				ImGui::Checkbox( "compile AAS (bspc)", &st.settings.compileAas );
				ImGui::Checkbox( "snap to 8 units", &st.settings.snap );
				if ( ImGui::Button( "Save Settings" ) ) {
					SaveSettings( st.settings );
					LogLine( st, "settings saved" );
				}
				ImGui::EndTabItem();
			}
			ImGui::EndTabBar();
		}
		ImGui::EndChild();

		// bottom log
		ImGui::BeginChild( "LogPane", ImVec2( 0, bottomH ), true );
		{
			static std::string logCache;
			static size_t logCacheCount = (size_t)-1;
			bool rebuilt = false;

			if ( logCacheCount != st.log.size() ) {
				logCache.clear();
				for ( const std::string &l : st.log ) {
					logCache += l;
					logCache += '\n';
				}
				logCacheCount = st.log.size();
				rebuilt = true;
			}
			if ( ImGui::SmallButton( "Copy Log" ) ) {
				ImGui::SetClipboardText( logCache.c_str() );
			}
			ImGui::SameLine();
		ImGui::Text( "%zu lines (Ctrl+A/C to copy selection)", st.log.size() );
		ImGui::SetNextItemWidth( -1 );
		ImGui::InputTextMultiline( "##log", logCache.data(), logCache.size() + 1,
			ImVec2( -1, ImGui::GetContentRegionAvail().y ), ImGuiInputTextFlags_ReadOnly );
			if ( rebuilt ) {
				ImGui::SetScrollHereY( 1.0f );
			}
		}
		ImGui::EndChild();

		ImGui::End();

		ImGui::PopStyleColor();
		ImGui::Render();
		glViewport( 0, 0, (int)( ImGui::GetIO().DisplaySize.x * ImGui::GetIO().DisplayFramebufferScale.x ),
			(int)( ImGui::GetIO().DisplaySize.y * ImGui::GetIO().DisplayFramebufferScale.y ) );
		glClearColor( 20.0f / 255.0f, 20.0f / 255.0f, 24.0f / 255.0f, 1.0f );
		glClear( GL_COLOR_BUFFER_BIT );
		RenderPreviewGL( st );
		ImGui_ImplOpenGL3_RenderDrawData( ImGui::GetDrawData() );
		SDL_GL_SwapWindow( window );
	}

	SaveSettings( st.settings );
	if ( g_previewVBO ) { glDeleteBuffers( 1, &g_previewVBO ); }
	if ( g_previewVAO ) { glDeleteVertexArrays( 1, &g_previewVAO ); }
	if ( g_previewShader ) { glDeleteProgram( g_previewShader ); }
	ImGui_ImplOpenGL3_Shutdown();
	ImGui_ImplSDL2_Shutdown();
	ImGui::DestroyContext();
	SDL_GL_DeleteContext( glContext );
	SDL_DestroyWindow( window );
	SDL_Quit();
	return 0;
}
