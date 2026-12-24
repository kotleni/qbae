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
#include <sstream>
#include <string>
#include <unordered_map>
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
#include "project.h"

namespace fs = std::filesystem;

// ---------- settings ------------------------------------------------------

struct Settings {
	std::string q3map2Path = "q3map2";
	std::string bspcPath = "bspc";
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
// outputDirAbs is the fs_game directory the .map/.bsp/.aas are written to.
static bool CompileStages( const MapDoc &doc, const std::string &outputDirAbs, const Settings &settings, const std::string &exeDir,
	int stages, std::vector<std::string> &log )
{
	std::string gameDir = fs::absolute( ExpandHome( outputDirAbs ) ).string();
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

static bool CompileMap( const MapDoc &doc, const std::string &outputDirAbs, const Settings &settings, const std::string &exeDir,
	bool withAas, std::vector<std::string> &log )
{
	return CompileStages( doc, outputDirAbs, settings, exeDir, withAas ? 15 : 7, log );
}

static void LaunchGame( const Settings &settings, const std::string &exeDir, const std::string &gameBase, const std::string &mapName, std::vector<std::string> &log )
{
	std::string engine = FindEngine( settings, exeDir );
	// launch windowed at low resolution so the editor stays usable alongside
	std::string cmd = ShellQuote( engine ) + " +set fs_game " + ShellQuote( gameBase ) +
		" +set r_fullscreen 0 +set r_mode -1 +set r_customwidth 960 +set r_customheight 540" +
		" +map " + ShellQuote( mapName ) + " >/dev/null 2>&1 &";
	log.push_back( "launch: " + cmd );
	int rc = system( cmd.c_str() );
	(void)rc;
}

// Copy project textures/ and scripts/ into the compile output dir (~/.q3a/<name>/).
static bool SyncProjectAssets( const ProjectInfo &proj, const std::string &outputDirAbs, std::vector<std::string> &log )
{
	std::error_code ec;
	fs::path out = fs::path( outputDirAbs );
	fs::create_directories( out / "maps", ec );
	fs::create_directories( out / "scripts", ec );
	fs::create_directories( out / "textures", ec );
	auto copyTree = [&]( const fs::path &srcDir, const fs::path &dstDir ) -> bool {
		if ( !fs::is_directory( srcDir, ec ) ) return true;
		for ( const auto &e : fs::recursive_directory_iterator( srcDir, ec ) ) {
			if ( ec ) break;
			if ( !e.is_regular_file( ec ) ) continue;
			fs::path rel = fs::relative( e.path(), srcDir, ec );
			fs::path dst = dstDir / rel;
			fs::create_directories( dst.parent_path(), ec );
			fs::copy_file( e.path(), dst, fs::copy_options::overwrite_existing, ec );
			if ( ec ) {
				log.push_back( "error: cannot copy " + e.path().string() + ": " + ec.message() );
				return false;
			}
		}
		return true;
	};
	if ( !copyTree( proj.root / "textures", out / "textures" ) ) return false;
	if ( !copyTree( proj.root / "scripts", out / "scripts" ) ) return false;
	log.push_back( "synced project assets -> " + out.string() );
	return true;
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

	// ---- projects screen / current project ----
	bool showProjects = true; // start screen; editor shown only with a project open
	bool hasProject = false;
	ProjectInfo project;
	std::vector<ProjectInfo> projectList;
	char projectNameBuf[128] = "";
	std::string projectError;
	ProjectFiles projectFiles;
	std::string savedDocText; // SerializeMap() snapshot for dirty checks

	// ---- pending modal actions ----
	// Unsaved-kind: 0 none, 1 switch level, 2 close project, 3 close shader, 4 open Create, 5 open shader
	int pendingKind = 0;
	std::string pendingAux;
	// Confirm-kind: 0 none, 1 delete project, 2 delete level, 3 delete texture, 4 delete shader
	int confirmKind = 0;
	std::string confirmTarget;
	std::string confirmMessage;
	bool wantOpenCreate = false;
	bool wantConfirmPopup = false;
	bool wantUnsavedPopup = false;

	// ---- create dialog ----
	int createType = 0; // 0 level(empty) 1 level(demo) 2 shader
	char createNameBuf[128] = "";
	std::string createError;

	// ---- shader text editor ----
	bool shaderOpen = false;
	std::string shaderRel; // relative to scripts/
	std::string shaderBuffer;
	std::string shaderSaved;
	bool shaderWantClose = false;

	// ---- TGA texture preview ----
	struct TexCacheEntry { unsigned int tex = 0; int w = 0, h = 0; };
	std::unordered_map<std::string, TexCacheEntry> texCache; // abs path -> GL texture
	bool texPreviewOpen = false;
	std::string texPreviewRel; // relative to textures/
	std::string texPreviewPath;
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

static bool HasLevelLoaded( const EditorState &st ); // defined with project helpers below

static void AddBrushCmd( EditorState &st )
{
	if ( !HasLevelLoaded( st ) ) {
		LogLine( st, "error: no level loaded - use + Create in the sidebar to make one" );
		return;
	}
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

// ---------- project helpers -------------------------------------------------

static void OpenShaderFile( EditorState &st, const std::string &rel );
static void EvictAllTexCache( EditorState &st );

static bool HasLevelLoaded( const EditorState &st )
{
	return st.hasProject && !st.doc.name.empty() && !st.doc.filePath.empty();
}

static bool DocIsDirty( const EditorState &st )
{
	std::string cur;
	if ( !SerializeMap( st.doc, cur ) ) return false;
	return cur != st.savedDocText;
}

static bool ShaderIsDirty( const EditorState &st )
{
	return st.shaderOpen && st.shaderBuffer != st.shaderSaved;
}

static bool AnyDirty( const EditorState &st )
{
	return DocIsDirty( st ) || ShaderIsDirty( st );
}

static void MarkDocSaved( EditorState &st )
{
	std::string cur;
	if ( SerializeMap( st.doc, cur ) ) {
		st.savedDocText = cur;
	}
}

static void RefreshProjects( EditorState &st )
{
	st.projectList = ListProjects();
}

static void RefreshProjectFiles( EditorState &st )
{
	if ( st.hasProject ) {
		st.projectFiles = ListProjectFiles( st.project );
	}
}

static bool SaveShaderFile( EditorState &st )
{
	if ( !st.shaderOpen ) return true;
	if ( !st.hasProject ) { LogLine( st, "error: no project open" ); return false; }
	fs::path path = st.project.root / "scripts" / st.shaderRel;
	std::ofstream out( path, std::ios::binary | std::ios::trunc );
	if ( !out ) { LogLine( st, "error: cannot write " + path.string() ); return false; }
	out << st.shaderBuffer;
	if ( !out ) { LogLine( st, "error: write failed: " + path.string() ); return false; }
	st.shaderSaved = st.shaderBuffer;
	LogLine( st, "saved " + path.string() );
	return true;
}

static bool SaveDoc( EditorState &st )
{
	if ( !st.hasProject ) { LogLine( st, "error: no project open" ); return false; }
	if ( st.doc.name.empty() ) { LogLine( st, "error: no level loaded - use Create to make one" ); return false; }
	std::string path = st.doc.filePath;
	if ( path.empty() ) {
		path = ProjectMapPath( st.project, st.doc.name ).string();
	}
	std::error_code ec;
	fs::create_directories( fs::path( path ).parent_path(), ec );
	std::string err;
	if ( !SaveMapFile( st.doc, path, err ) ) {
		LogLine( st, "error: " + err );
		return false;
	}
	st.doc.filePath = path;
	MarkDocSaved( st );
	st.project.lastLevel = st.doc.name;
	WriteProjectMeta( st.project, err );
	snprintf( st.pathBuf, sizeof( st.pathBuf ), "%s", path.c_str() );
	RefreshProjectFiles( st );
	LogLine( st, "saved " + path );
	return true;
}

static bool LoadLevel( EditorState &st, const std::string &base )
{
	std::string err;
	fs::path path = ProjectMapPath( st.project, base );
	MapDoc nd;
	if ( !LoadMapFile( nd, path.string(), err ) ) {
		LogLine( st, "error: " + err );
		return false;
	}
	st.doc = nd;
	st.selBrush = st.selEntity = -1;
	MarkDocSaved( st );
	st.project.lastLevel = base;
	WriteProjectMeta( st.project, err );
	snprintf( st.pathBuf, sizeof( st.pathBuf ), "%s", path.string().c_str() );
	LogLine( st, "opened level " + path.string() );
	return true;
}

static void UnloadDoc( EditorState &st )
{
	st.doc = MapDoc();
	st.doc.name.clear();
	st.doc.filePath.clear();
	st.selBrush = st.selEntity = -1;
	MarkDocSaved( st );
	st.pathBuf[0] = 0;
}

static void CloseShaderWindow( EditorState &st )
{
	st.shaderOpen = false;
	st.shaderRel.clear();
	st.shaderBuffer.clear();
	st.shaderSaved.clear();
}

static void DoCloseProject( EditorState &st )
{
	EvictAllTexCache( st );
	CloseShaderWindow( st );
	st.texPreviewOpen = false;
	UnloadDoc( st );
	std::string name = st.project.name;
	st.hasProject = false;
	st.project = ProjectInfo();
	st.projectFiles = ProjectFiles();
	st.showProjects = true;
	RefreshProjects( st );
	if ( !name.empty() ) LogLine( st, "closed project " + name );
}

static bool OpenProjectByName( EditorState &st, const std::string &name )
{
	ProjectInfo p;
	p.name = name;
	p.root = ProjectRoot( name );
	std::error_code ec;
	if ( !fs::is_directory( p.root, ec ) ) {
		LogLine( st, "error: project not found: " + p.root.string() );
		return false;
	}
	ReadProjectMeta( p );
	EvictAllTexCache( st );
	CloseShaderWindow( st );
	st.texPreviewOpen = false;
	st.project = p;
	st.hasProject = true;
	st.showProjects = false;
	RefreshProjectFiles( st );
	LogLine( st, "opened project " + name + " (" + p.root.string() + ")" );

	// Restore last opened level (fallback: first level, else none).
	std::string level;
	if ( !p.lastLevel.empty() &&
	     std::find( st.projectFiles.maps.begin(), st.projectFiles.maps.end(), p.lastLevel ) != st.projectFiles.maps.end() ) {
		level = p.lastLevel;
	} else if ( !st.projectFiles.maps.empty() ) {
		level = st.projectFiles.maps[0];
	}
	if ( !level.empty() ) {
		LoadLevel( st, level );
	} else {
		UnloadDoc( st );
		LogLine( st, "no levels in project yet - use Create (sidebar) to make one" );
	}
	return true;
}

// Run a pending action recorded before an Unsaved-changes resolution.
static void ExecutePending( EditorState &st )
{
	int kind = st.pendingKind;
	std::string aux = st.pendingAux;
	st.pendingKind = 0;
	st.pendingAux.clear();
	switch ( kind ) {
		case 1: LoadLevel( st, aux ); break;
		case 2: DoCloseProject( st ); break;
		case 3: CloseShaderWindow( st ); break;
		case 4: st.wantOpenCreate = true; break;
		case 5: OpenShaderFile( st, aux ); break;
		default: break;
	}
}

static void RequestUnsavedThen( EditorState &st, int kind, const std::string &aux = "" )
{
	st.pendingKind = kind;
	st.pendingAux = aux;
	// Opened at top level in main(): popup IDs are scoped to the ID stack,
	// so OpenPopup from inside a child window would never match BeginPopupModal.
	st.wantUnsavedPopup = true;
}

static void RequestSwitchLevel( EditorState &st, const std::string &base )
{
	if ( HasLevelLoaded( st ) && st.doc.name == base ) return;
	if ( AnyDirty( st ) ) {
		RequestUnsavedThen( st, 1, base );
	} else {
		LoadLevel( st, base );
	}
}

static void RequestCloseProject( EditorState &st )
{
	if ( AnyDirty( st ) ) {
		RequestUnsavedThen( st, 2 );
	} else {
		DoCloseProject( st );
	}
}

static bool CompileCurrent( EditorState &st, int stages )
{
	if ( !st.hasProject ) { LogLine( st, "error: no project open" ); return false; }
	if ( !HasLevelLoaded( st ) ) { LogLine( st, "error: no level loaded" ); return false; }
	std::string output = CompileOutputDir( st.project.name ).string();
	// Sync textures/scripts so Run never launches with missing (dev) textures.
	if ( !SyncProjectAssets( st.project, output, st.log ) ) return false;
	bool ok = CompileStages( st.doc, output, st.settings, st.exeDir, stages, st.log );
	SaveSettings( st.settings );
	return ok;
}

static bool CompileAllProject( EditorState &st )
{
	if ( !st.hasProject ) { LogLine( st, "error: no project open" ); return false; }
	if ( ShaderIsDirty( st ) && !SaveShaderFile( st ) ) return false;
	if ( HasLevelLoaded( st ) && DocIsDirty( st ) && !SaveDoc( st ) ) return false;
	RefreshProjectFiles( st );
	if ( st.projectFiles.maps.empty() ) { LogLine( st, "error: project has no levels to compile" ); return false; }
	std::string output = CompileOutputDir( st.project.name ).string();
	if ( !SyncProjectAssets( st.project, output, st.log ) ) return false;
	int stages = st.settings.compileAas ? 15 : 7;
	int okCount = 0, failCount = 0;
	std::vector<std::string> levels = st.projectFiles.maps;
	for ( const std::string &base : levels ) {
		LogLine( st, "== compile level " + base + " ==" );
		MapDoc d;
		std::string err;
		fs::path path = ProjectMapPath( st.project, base );
		if ( !LoadMapFile( d, path.string(), err ) ) {
			LogLine( st, "error: " + err );
			failCount++;
			continue;
		}
		if ( CompileStages( d, output, st.settings, st.exeDir, stages, st.log ) ) okCount++;
		else failCount++;
	}
	LogLine( st, "compile all: " + std::to_string( okCount ) + " ok, " + std::to_string( failCount ) + " failed -> " + output );
	SaveSettings( st.settings );
	return failCount == 0;
}

static bool LaunchCurrent( EditorState &st )
{
	if ( !st.hasProject ) { LogLine( st, "error: no project open" ); return false; }
	if ( !HasLevelLoaded( st ) ) { LogLine( st, "error: no level loaded" ); return false; }
	fs::path bsp = CompileOutputDir( st.project.name ) / "maps" / ( st.doc.name + ".bsp" );
	std::error_code ec;
	if ( !fs::exists( bsp, ec ) ) {
		LogLine( st, "error: " + bsp.string() + " not compiled yet - compile first" );
		return false;
	}
	LaunchGame( st.settings, st.exeDir, st.project.name, st.doc.name, st.log );
	return true;
}

static void stagesMenuItem( EditorState &st, const char *label, int stages )
{
	if ( ImGui::MenuItem( label ) ) {
		CompileCurrent( st, stages );
	}
}

// ---------- projects screen / sidebar / modals / preview windows ------------

static void EvictTexCacheEntry( EditorState &st, const std::string &absPath )
{
	auto it = st.texCache.find( absPath );
	if ( it != st.texCache.end() ) {
		if ( it->second.tex ) glDeleteTextures( 1, &it->second.tex );
		st.texCache.erase( it );
	}
}

static void EvictAllTexCache( EditorState &st )
{
	for ( auto &kv : st.texCache ) {
		if ( kv.second.tex ) glDeleteTextures( 1, &kv.second.tex );
	}
	st.texCache.clear();
}

static void OpenShaderFile( EditorState &st, const std::string &rel )
{
	if ( !st.hasProject ) return;
	fs::path path = st.project.root / "scripts" / rel;
	std::ifstream in( path, std::ios::binary );
	if ( !in ) { LogLine( st, "error: cannot open " + path.string() ); return; }
	std::string content( ( std::istreambuf_iterator<char>( in ) ), std::istreambuf_iterator<char>() );
	st.shaderRel = rel;
	st.shaderBuffer = content;
	st.shaderSaved = content;
	st.shaderOpen = true;
	st.shaderWantClose = false;
	LogLine( st, "opened script " + path.string() );
}

static void RequestOpenShader( EditorState &st, const std::string &rel )
{
	if ( st.shaderOpen && st.shaderRel == rel ) return;
	if ( ShaderIsDirty( st ) ) {
		RequestUnsavedThen( st, 5, rel );
	} else {
		OpenShaderFile( st, rel );
	}
}

static void RequestDeleteProject( EditorState &st, const std::string &name )
{
	st.confirmKind = 1;
	st.confirmTarget = name;
	st.confirmMessage = "Delete project '" + name + "' and all its files in ~/.qbae/projects/?\n"
		"The compiled output in ~/.q3a/" + name + "/ will NOT be removed.";
	st.wantConfirmPopup = true; // opened at top level (ID-stack scoping, see RequestUnsavedThen)
}

static void RequestDeleteProjectFile( EditorState &st, const std::string &relGeneric )
{
	st.confirmKind = 5;
	st.confirmTarget = relGeneric;
	st.confirmMessage = "Delete file '" + relGeneric + "' from the project?";
	fs::path rel( relGeneric );
	if ( rel.parent_path().generic_string() == "maps" && rel.extension() == ".map" &&
	     HasLevelLoaded( st ) && st.doc.name == rel.stem().string() && DocIsDirty( st ) ) {
		st.confirmMessage += "\nThis level has unsaved changes, which will be lost.";
	}
	st.wantConfirmPopup = true;
}

static void ExecuteConfirm( EditorState &st )
{
	int kind = st.confirmKind;
	std::string target = st.confirmTarget;
	st.confirmKind = 0;
	st.confirmTarget.clear();
	std::error_code ec;
	std::string err;
	switch ( kind ) {
		case 1: // delete project (source only; ~/.q3a/<name> output is kept)
			if ( DeleteProject( target, err ) ) {
				LogLine( st, "deleted project " + target + " (source only; compiled output in ~/.q3a/" + target + "/ kept)" );
				RefreshProjects( st );
			} else {
				LogLine( st, "error: " + err );
			}
			break;
		case 5: { // delete an arbitrary project file (tree rows)
			fs::path rel( target );
			fs::path path = st.project.root / rel;
			if ( !fs::remove( path, ec ) ) {
				LogLine( st, "error: cannot delete " + path.string() );
				break;
			}
			std::string parent = rel.parent_path().generic_string();
			if ( parent == "maps" && rel.extension() == ".map" &&
			     HasLevelLoaded( st ) && st.doc.name == rel.stem().string() ) {
				UnloadDoc( st );
				st.project.lastLevel.clear();
				WriteProjectMeta( st.project, err );
			}
			if ( parent.rfind( "textures", 0 ) == 0 ) {
				std::string afterTex = rel.generic_string().substr( std::string( "textures/" ).size() );
				EvictTexCacheEntry( st, path.string() );
				if ( st.texPreviewOpen && st.texPreviewRel == afterTex ) st.texPreviewOpen = false;
			}
			if ( parent.rfind( "scripts", 0 ) == 0 ) {
				std::string afterScripts = rel.generic_string().substr( std::string( "scripts/" ).size() );
				if ( st.shaderOpen && st.shaderRel == afterScripts ) CloseShaderWindow( st );
			}
			RefreshProjectFiles( st );
			LogLine( st, "deleted file " + path.string() );
			break;
		}
		default: break;
	}
}

static void DrawConfirmModal( EditorState &st )
{
	if ( ImGui::BeginPopupModal( "Confirm##modal", nullptr, ImGuiWindowFlags_AlwaysAutoResize ) ) {
		ImGui::TextWrapped( "%s", st.confirmMessage.c_str() );
		ImGui::Spacing();
		const char *label = ( st.confirmKind == 1 ) ? "Delete Project" : "Delete";
		if ( ImGui::Button( label ) ) {
			ExecuteConfirm( st );
			ImGui::CloseCurrentPopup();
		}
		ImGui::SameLine();
		if ( ImGui::Button( "Cancel" ) ) {
			st.confirmKind = 0;
			st.confirmTarget.clear();
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}
}

static void DrawUnsavedModal( EditorState &st )
{
	if ( ImGui::BeginPopupModal( "Unsaved Changes##modal", nullptr, ImGuiWindowFlags_AlwaysAutoResize ) ) {
		ImGui::Text( "You have unsaved changes:" );
		if ( DocIsDirty( st ) ) {
			ImGui::BulletText( "level %s", HasLevelLoaded( st ) ? st.doc.name.c_str() : "(unsaved)" );
		}
		if ( ShaderIsDirty( st ) ) {
			ImGui::BulletText( "script scripts/%s", st.shaderRel.c_str() );
		}
		ImGui::Spacing();
		if ( ImGui::Button( "Save" ) ) {
			bool ok = true;
			if ( DocIsDirty( st ) ) ok = SaveDoc( st );
			if ( ok && ShaderIsDirty( st ) ) ok = SaveShaderFile( st );
			ImGui::CloseCurrentPopup();
			if ( ok ) {
				ExecutePending( st );
			} else {
				st.pendingKind = 0;
				st.pendingAux.clear();
				LogLine( st, "error: save failed, action cancelled" );
			}
		}
		ImGui::SameLine();
		if ( ImGui::Button( "Discard" ) ) {
			ImGui::CloseCurrentPopup();
			ExecutePending( st );
		}
		ImGui::SameLine();
		if ( ImGui::Button( "Cancel" ) ) {
			st.pendingKind = 0;
			st.pendingAux.clear();
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}
}

static std::string TrimmedCopy( const std::string &s )
{
	size_t a = s.find_first_not_of( " \t\r\n" );
	if ( a == std::string::npos ) return "";
	size_t b = s.find_last_not_of( " \t\r\n" );
	return s.substr( a, b - a + 1 );
}

static void DrawCreateModal( EditorState &st )
{
	if ( ImGui::BeginPopupModal( "Create Item##modal", nullptr, ImGuiWindowFlags_AlwaysAutoResize ) ) {
		ImGui::Text( "Create in project %s:", st.project.name.c_str() );
		ImGui::RadioButton( "Level (empty)", &st.createType, 0 );
		ImGui::RadioButton( "Level (demo template)", &st.createType, 1 );
		ImGui::RadioButton( "Shader script", &st.createType, 2 );
		ImGui::Spacing();
		ImGui::SetNextItemWidth( 320 );
		bool enterPressed = ImGui::InputTextWithHint( "name", "e.g. arena2", st.createNameBuf, sizeof( st.createNameBuf ),
			ImGuiInputTextFlags_EnterReturnsTrue );
		// target preview
		{
			std::string raw = TrimmedCopy( st.createNameBuf );
			std::string nm = ( st.createType == 2 ) ? StripKnownSuffix( raw, ".shader" ) : StripKnownSuffix( raw, ".map" );
			ImGui::TextDisabled( "%s", ( st.createType == 2 )
				? ( "scripts/" + nm + ".shader" ).c_str()
				: ( "maps/" + nm + ".map" ).c_str() );
		}
		if ( !st.createError.empty() ) {
			ImGui::TextColored( ImVec4( 1.0f, 0.45f, 0.45f, 1.0f ), "%s", st.createError.c_str() );
		}
		ImGui::Spacing();
		bool createPressed = enterPressed || ImGui::Button( "Create" );
		ImGui::SameLine();
		bool cancelPressed = ImGui::Button( "Cancel" );
		if ( cancelPressed ) {
			st.createError.clear();
			ImGui::CloseCurrentPopup();
		} else if ( createPressed ) {
			std::string raw = TrimmedCopy( st.createNameBuf );
			std::string name = ( st.createType == 2 ) ? StripKnownSuffix( raw, ".shader" ) : StripKnownSuffix( raw, ".map" );
			std::string err;
			if ( !IsValidItemName( name, err ) ) {
				st.createError = err;
			} else if ( st.createType == 2 ) {
				fs::path path = st.project.root / "scripts" / ( name + ".shader" );
				std::error_code ec;
				if ( fs::exists( path, ec ) ) {
					st.createError = "scripts/" + name + ".shader already exists";
				} else {
					std::ofstream out( path, std::ios::binary );
					if ( !out ) {
						st.createError = "cannot write " + path.string();
					} else {
						out << MakeShaderTemplate( st.project );
						out.close();
						st.createError.clear();
						st.createNameBuf[0] = 0;
						RefreshProjectFiles( st );
						LogLine( st, "created shader " + path.string() + " (click it in the tree to edit)" );
						ImGui::CloseCurrentPopup();
					}
				}
			} else {
				fs::path path = ProjectMapPath( st.project, name );
				std::error_code ec;
				if ( fs::exists( path, ec ) ) {
					st.createError = "maps/" + name + ".map already exists";
				} else {
					MapDoc nd = ( st.createType == 1 ) ? MakeDemoMap() : MapDoc();
					nd.name = name;
					std::string serr;
					if ( !SaveMapFile( nd, path.string(), serr ) ) {
						st.createError = serr;
					} else {
						st.createError.clear();
						st.createNameBuf[0] = 0;
						RefreshProjectFiles( st );
						LogLine( st, "created level " + path.string() );
						ImGui::CloseCurrentPopup();
						LoadLevel( st, name );
					}
				}
			}
		}
		ImGui::EndPopup();
	}
}

static void DrawProjectsScreen( EditorState &st )
{
	ImVec2 avail = ImGui::GetContentRegionAvail();
	float w = std::min( avail.x, 640.0f );
	ImGui::SetCursorPosX( ( avail.x - w ) * 0.5f );
	ImGui::BeginChild( "ProjectsPane", ImVec2( w, std::min( avail.y, 580.0f ) ), true );
	ImGui::Text( "qbae level editor - Projects" );
	ImGui::TextDisabled( "Projects root: %s", ProjectsRoot().string().c_str() );
	ImGui::Separator();
	ImGui::BeginChild( "ProjectList", ImVec2( 0, 260 ), true );
	if ( st.projectList.empty() ) {
		ImGui::TextDisabled( "No projects yet. Name one below and click Create Project." );
	} else {
		for ( const ProjectInfo &p : st.projectList ) {
			ImGui::PushID( p.name.c_str() );
			ImGui::Text( "%s", p.name.c_str() );
			if ( !p.lastLevel.empty() ) {
				ImGui::SameLine();
				ImGui::TextDisabled( "(last level: %s)", p.lastLevel.c_str() );
			}
			ImGui::SameLine( w - 190.0f );
			if ( ImGui::SmallButton( "Open" ) ) {
				OpenProjectByName( st, p.name );
			}
			ImGui::SameLine();
			if ( ImGui::SmallButton( "Delete" ) ) {
				RequestDeleteProject( st, p.name );
			}
			ImGui::PopID();
		}
	}
	ImGui::EndChild();
	ImGui::Spacing();
	ImGui::SetNextItemWidth( 320 );
	bool enterPressed = ImGui::InputTextWithHint( "project name", "e.g. myarena", st.projectNameBuf, sizeof( st.projectNameBuf ),
		ImGuiInputTextFlags_EnterReturnsTrue );
	ImGui::SameLine();
	bool createPressed = enterPressed || ImGui::Button( "Create Project" );
	ImGui::SameLine();
	if ( ImGui::Button( "Refresh" ) ) {
		RefreshProjects( st );
	}
	if ( !st.projectError.empty() ) {
		ImGui::TextColored( ImVec4( 1.0f, 0.45f, 0.45f, 1.0f ), "%s", st.projectError.c_str() );
	}
	ImGui::TextDisabled( "Creating a project seeds demo textures + custom.shader and opens it." );
	if ( createPressed ) {
		std::string name = TrimmedCopy( st.projectNameBuf );
		ProjectInfo created;
		std::string err;
		if ( !CreateProject( name, created, err ) ) {
			st.projectError = err;
		} else {
			st.projectError.clear();
			st.projectNameBuf[0] = 0;
			RefreshProjects( st );
			LogLine( st, "created project " + created.root.string() );
			OpenProjectByName( st, created.name );
		}
	}
	ImGui::EndChild();
}

static void OpenTexturePreview( EditorState &st, const std::string &rel )
{
	st.texPreviewRel = rel;
	st.texPreviewPath = ( st.project.root / "textures" / rel ).string();
	st.texPreviewOpen = true;
}

static std::string LowerAscii( std::string s )
{
	for ( char &c : s ) c = (char)std::tolower( (unsigned char)c );
	return s;
}

// Recursive project file tree: every file under the project root, folders
// collapsible. Click behavior by type/location; everything else is listed
// (and deletable) but has no open action.
static void DrawProjectTreeDir( EditorState &st, const std::string &relDir )
{
	std::error_code ec;
	fs::path dir = relDir.empty() ? st.project.root : ( st.project.root / relDir );
	std::vector<fs::directory_entry> entries;
	for ( const auto &e : fs::directory_iterator( dir, ec ) ) {
		if ( ec ) break;
		entries.push_back( e );
	}
	std::sort( entries.begin(), entries.end(), []( const fs::directory_entry &a, const fs::directory_entry &b ) {
		bool ad = a.is_directory(), bd = b.is_directory();
		if ( ad != bd ) return ad; // folders first
		return a.path().filename().string() < b.path().filename().string();
	} );
	for ( const auto &e : entries ) {
		std::string name = e.path().filename().string();
		std::string rel = relDir.empty() ? name : ( relDir + "/" + name );
		ImGui::PushID( ( "tree:" + rel ).c_str() );
		if ( e.is_directory( ec ) ) {
			if ( ImGui::TreeNodeEx( ( name + "/" ).c_str(), ImGuiTreeNodeFlags_DefaultOpen ) ) {
				DrawProjectTreeDir( st, rel );
				ImGui::TreePop();
			}
		} else {
			fs::path rp( rel );
			std::string ext = LowerAscii( rp.extension().string() );
			std::string parent = rp.parent_path().generic_string();
			bool selected = false;
			if ( ext == ".map" && parent == "maps" ) {
				selected = HasLevelLoaded( st ) && st.doc.name == rp.stem().string();
			} else if ( ext == ".tga" && parent.rfind( "textures", 0 ) == 0 ) {
				selected = st.texPreviewOpen && st.texPreviewRel == rel.substr( std::string( "textures/" ).size() );
			} else if ( ext == ".shader" && parent.rfind( "scripts", 0 ) == 0 ) {
				selected = st.shaderOpen && st.shaderRel == rel.substr( std::string( "scripts/" ).size() );
			}
			if ( ImGui::Selectable( name.c_str(), selected, 0, ImVec2( 165.0f, 0 ) ) ) {
				if ( ext == ".map" && parent == "maps" ) {
					RequestSwitchLevel( st, rp.stem().string() );
				} else if ( ext == ".tga" && parent.rfind( "textures", 0 ) == 0 ) {
					OpenTexturePreview( st, rel.substr( std::string( "textures/" ).size() ) );
				} else if ( ext == ".shader" && parent.rfind( "scripts", 0 ) == 0 ) {
					RequestOpenShader( st, rel.substr( std::string( "scripts/" ).size() ) );
				} else {
					LogLine( st, "no action for file " + rel );
				}
			}
			ImGui::SameLine();
			if ( ImGui::SmallButton( "x" ) ) RequestDeleteProjectFile( st, rel );
		}
		ImGui::PopID();
	}
}

static void DrawProjectSidebar( EditorState &st, float height )
{
	ImGui::BeginChild( "ProjectPane", ImVec2( 250.0f, height ), true );
	ImGui::Text( "%s", st.project.name.c_str() );
	ImGui::TextDisabled( "Output: ~/.q3a/%s/", st.project.name.c_str() );
	if ( ImGui::Button( "+ Create" ) ) {
		st.createError.clear();
		if ( DocIsDirty( st ) ) {
			RequestUnsavedThen( st, 4 );
		} else {
			st.wantOpenCreate = true; // opened at top level in main() (ID-stack scoping)
		}
	}
	ImGui::SameLine();
	if ( ImGui::Button( "Close Project" ) ) {
		RequestCloseProject( st );
	}
	ImGui::Separator();
	if ( ImGui::SmallButton( "Refresh files" ) ) {
		RefreshProjectFiles( st );
	}
	ImGui::SameLine( 150.0f );
	ImGui::TextDisabled( "%s", st.project.root.string().c_str() );
	ImGui::Separator();

	DrawProjectTreeDir( st, "" );
	ImGui::EndChild();
}

static int ShaderTextResizeCb( ImGuiInputTextCallbackData *data )
{
	if ( data->EventFlag == ImGuiInputTextFlags_CallbackResize ) {
		std::string *s = (std::string *)data->UserData;
		s->resize( (size_t)data->BufTextLen );
		data->Buf = s->data();
	}
	return 0;
}

static void DrawShaderEditorWindow( EditorState &st )
{
	if ( !st.shaderOpen ) return;
	std::string title = "Script: " + st.shaderRel + ( ShaderIsDirty( st ) ? " *" : "" );
	ImGui::SetNextWindowSize( ImVec2( 560, 420 ), ImGuiCond_FirstUseEver );
	if ( ImGui::Begin( title.c_str(), nullptr ) ) {
		if ( ImGui::Button( "Save" ) ) {
			SaveShaderFile( st );
		}
		ImGui::SameLine();
		if ( ImGui::Button( "Close" ) ) {
			st.shaderWantClose = true;
		}
		ImGui::SameLine();
		ImGui::TextDisabled( "%s", ( st.project.root / "scripts" / st.shaderRel ).string().c_str() );
		ImVec2 avail = ImGui::GetContentRegionAvail();
		ImGui::InputTextMultiline( "##shadertext", st.shaderBuffer.data(), st.shaderBuffer.size() + 1,
			ImVec2( -1.0f, std::max( avail.y, 50.0f ) ),
			ImGuiInputTextFlags_CallbackResize, &ShaderTextResizeCb, (void *)&st.shaderBuffer );
	}
	ImGui::End();
	if ( st.shaderWantClose ) {
		st.shaderWantClose = false;
		if ( ShaderIsDirty( st ) ) {
			RequestUnsavedThen( st, 3 );
		} else {
			CloseShaderWindow( st );
		}
	}
}

static void DrawTexturePreviewWindow( EditorState &st )
{
	if ( !st.texPreviewOpen || !st.hasProject ) return;
	const std::string &absPath = st.texPreviewPath;
	auto it = st.texCache.find( absPath );
	if ( it == st.texCache.end() ) {
		int w = 0, h = 0;
		std::vector<unsigned char> rgba;
		std::string err;
		if ( !LoadTGAFile( absPath, w, h, rgba, err ) ) {
			LogLine( st, "error: " + err );
			st.texPreviewOpen = false;
			return;
		}
		GLuint tex = 0;
		glGenTextures( 1, &tex );
		glBindTexture( GL_TEXTURE_2D, tex );
		glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR );
		glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR );
		glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
		glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
		glTexImage2D( GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data() );
		glBindTexture( GL_TEXTURE_2D, 0 );
		EditorState::TexCacheEntry entry;
		entry.tex = tex; entry.w = w; entry.h = h;
		it = st.texCache.emplace( absPath, entry ).first;
	}
	std::string title = "Texture: " + st.texPreviewRel;
	ImGui::SetNextWindowSize( ImVec2( 440, 500 ), ImGuiCond_FirstUseEver );
	if ( ImGui::Begin( title.c_str(), &st.texPreviewOpen ) ) {
		ImGui::Text( "%s  (%dx%d)", st.texPreviewRel.c_str(), it->second.w, it->second.h );
		ImGui::TextDisabled( "%s", absPath.c_str() );
		ImVec2 avail = ImGui::GetContentRegionAvail();
		float scale = std::min( avail.x / (float)it->second.w, avail.y / (float)it->second.h );
		if ( scale <= 0 ) scale = 1.0f;
		ImVec2 sz( it->second.w * scale, it->second.h * scale );
		ImGui::Image( (ImTextureID)(uintptr_t)it->second.tex, sz );
	}
	ImGui::End();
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
		std::string outputDir = argv[3];
		if ( argc >= 5 ) settings.q3map2Path = argv[4];
		if ( argc >= 6 ) settings.bspcPath = argv[5];
		std::vector<std::string> log;
		bool ok = CompileMap( doc, outputDir, settings, exeDir, true, log );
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
	UnloadDoc( st );
	st.showProjects = true;
	RefreshProjects( st );
	LogLine( st, "qbae level editor - pick or create a project to start" );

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

		// menu bar (editor only; the projects start screen has none)
		float menuBarH = 0.0f;
		if ( !st.showProjects && ImGui::BeginMainMenuBar() ) {
			menuBarH = ImGui::GetWindowHeight();
			if ( ImGui::BeginMenu( "File" ) ) {
				if ( ImGui::MenuItem( "Save Map" ) ) {
					SaveDoc( st );
				}
				ImGui::Separator();
				if ( ImGui::MenuItem( "Close Project" ) ) {
					RequestCloseProject( st );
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
							if ( !HasLevelLoaded( st ) ) {
								LogLine( st, "error: no level loaded - use + Create in the sidebar to make one" );
								break;
							}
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
				if ( ImGui::MenuItem( "Compile All Levels (project)" ) ) {
					CompileAllProject( st );
				}
				if ( ImGui::MenuItem( "Run (Compile + Launch)" ) ) {
					if ( SaveDoc( st ) && CompileCurrent( st, st.settings.compileAas ? 15 : 7 ) ) {
						LaunchCurrent( st );
					}
				}
				if ( ImGui::MenuItem( "Launch in Game" ) ) {
					LaunchCurrent( st );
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
		float sidebarW = 258.0f;

		if ( st.showProjects ) {
			DrawProjectsScreen( st );
		} else {
		// left sidebar: project file tree (maps / textures / scripts)
		DrawProjectSidebar( st, avail.y - bottomH - 8 );
		ImGui::SameLine();

		// left: Hammer-style 2x2 viewports (Top/Front/Side/3D)
		ImGui::BeginChild( "LeftPane", ImVec2( avail.x - sidebarW - rightW - 16, avail.y - bottomH - 8 ), false );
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
				ImGui::Text( "Project / Level" );
				ImGui::TextDisabled( "project: %s", st.project.name.c_str() );
				ImGui::TextDisabled( "%s", st.project.root.string().c_str() );
				if ( HasLevelLoaded( st ) ) {
					ImGui::TextDisabled( "level: %s%s", st.doc.name.c_str(), DocIsDirty( st ) ? " *" : "" );
					ImGui::TextDisabled( "%s", st.doc.filePath.c_str() );
				} else {
					ImGui::TextDisabled( "level: (none - use + Create in the sidebar)" );
				}
				ImGui::TextDisabled( "compile output (fs_game): %s", CompileOutputDir( st.project.name ).string().c_str() );
				ImGui::TextDisabled( "Switch/delete levels in the sidebar tree." );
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
		} // end editor (project open)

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

		if ( st.wantOpenCreate ) {
			st.wantOpenCreate = false;
			st.createError.clear();
			ImGui::OpenPopup( "Create Item##modal" );
		}
		if ( st.wantConfirmPopup ) {
			st.wantConfirmPopup = false;
			ImGui::OpenPopup( "Confirm##modal" );
		}
		if ( st.wantUnsavedPopup ) {
			st.wantUnsavedPopup = false;
			ImGui::OpenPopup( "Unsaved Changes##modal" );
		}
		DrawCreateModal( st );
		DrawConfirmModal( st );
		DrawUnsavedModal( st );
		DrawShaderEditorWindow( st );
		DrawTexturePreviewWindow( st );

		ImGui::Render();
		glViewport( 0, 0, (int)( ImGui::GetIO().DisplaySize.x * ImGui::GetIO().DisplayFramebufferScale.x ),
			(int)( ImGui::GetIO().DisplaySize.y * ImGui::GetIO().DisplayFramebufferScale.y ) );
		glClearColor( 20.0f / 255.0f, 20.0f / 255.0f, 24.0f / 255.0f, 1.0f );
		glClear( GL_COLOR_BUFFER_BIT );
		RenderPreviewGL( st );
		ImGui_ImplOpenGL3_RenderDrawData( ImGui::GetDrawData() );
		SDL_GL_SwapWindow( window );
	}

	EvictAllTexCache( st );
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
