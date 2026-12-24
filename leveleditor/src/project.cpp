// Project storage for the qbae level editor (see project.h).
#include "project.h"

#include "mapdoc.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>

std::string HomeDir()
{
	const char *home = getenv( "HOME" );
	return home ? std::string( home ) : std::string( "." );
}

fs::path ProjectsRoot() { return fs::path( HomeDir() ) / ".qbae" / "projects"; }
fs::path ProjectRoot( const std::string &name ) { return ProjectsRoot() / name; }
fs::path CompileOutputDir( const std::string &name ) { return fs::path( HomeDir() ) / ".q3a" / name; }
fs::path ProjectMetaPath( const ProjectInfo &p ) { return p.root / "project.txt"; }
fs::path ProjectMapPath( const ProjectInfo &p, const std::string &levelBase )
{
	return p.root / "maps" / ( levelBase + ".map" );
}

bool IsValidItemName( const std::string &name, std::string &err )
{
	if ( name.empty() ) { err = "name is empty"; return false; }
	if ( name == "." || name == ".." ) { err = "name must not be '.' or '..'"; return false; }
	if ( name.size() > 64 ) { err = "name is too long (max 64)"; return false; }
	for ( unsigned char c : name ) {
		if ( !std::isalnum( c ) && c != '_' && c != '-' ) {
			err = "name may only contain letters, digits, '_' and '-'";
			return false;
		}
	}
	return true;
}

std::string StripKnownSuffix( std::string name, const std::string &suffix )
{
	if ( name.size() > suffix.size() &&
	     name.compare( name.size() - suffix.size(), suffix.size(), suffix ) == 0 ) {
		name.resize( name.size() - suffix.size() );
	}
	return name;
}

bool ReadProjectMeta( ProjectInfo &p )
{
	p.lastLevel.clear();
	std::ifstream in( ProjectMetaPath( p ) );
	if ( !in ) return false;
	std::string line;
	while ( std::getline( in, line ) ) {
		if ( !line.empty() && line.back() == '\r' ) line.pop_back();
		auto eq = line.find( '=' );
		if ( eq == std::string::npos ) continue;
		std::string k = line.substr( 0, eq ), v = line.substr( eq + 1 );
		if ( k == "lastLevel" ) p.lastLevel = v;
	}
	return true;
}

bool WriteProjectMeta( const ProjectInfo &p, std::string &err )
{
	std::error_code ec;
	fs::create_directories( p.root, ec );
	std::ofstream out( ProjectMetaPath( p ) );
	if ( !out ) { err = "cannot write " + ProjectMetaPath( p ).string(); return false; }
	out << "name=" << p.name << "\n"
	    << "lastLevel=" << p.lastLevel << "\n";
	return (bool)out;
}

std::vector<ProjectInfo> ListProjects()
{
	std::vector<ProjectInfo> out;
	std::error_code ec;
	fs::path root = ProjectsRoot();
	if ( !fs::is_directory( root, ec ) ) return out;
	for ( const auto &e : fs::directory_iterator( root, ec ) ) {
		if ( ec ) break;
		if ( !e.is_directory( ec ) ) continue;
		ProjectInfo p;
		p.name = e.path().filename().string();
		p.root = e.path();
		ReadProjectMeta( p );
		out.push_back( p );
	}
	std::sort( out.begin(), out.end(), []( const ProjectInfo &a, const ProjectInfo &b ) { return a.name < b.name; } );
	return out;
}

bool CreateProject( const std::string &name, ProjectInfo &out, std::string &err )
{
	if ( !IsValidItemName( name, err ) ) return false;
	ProjectInfo p;
	p.name = name;
	p.root = ProjectRoot( name );
	std::error_code ec;
	if ( fs::exists( p.root, ec ) ) { err = "project '" + name + "' already exists"; return false; }
	fs::create_directories( p.root / "maps", ec );
	fs::create_directories( p.root / "textures" / "custom", ec );
	fs::create_directories( p.root / "scripts", ec );
	if ( ec ) { err = "cannot create project directories: " + ec.message(); return false; }

	// Seed the demo texture set + shader so a first level compiles as-is.
	if ( !WriteDemoTextures( ( p.root / "textures" / "custom" ).string(), err ) ||
	     !WriteCustomShader( ( p.root / "scripts" ).string(), err ) ) {
		fs::remove_all( p.root, ec );
		err = "cannot seed demo textures/shader: " + err;
		return false;
	}
	p.lastLevel.clear();
	if ( !WriteProjectMeta( p, err ) ) {
		fs::remove_all( p.root, ec );
		return false;
	}
	out = p;
	return true;
}

bool DeleteProject( const std::string &name, std::string &err )
{
	std::string verr;
	if ( !IsValidItemName( name, verr ) ) { err = verr; return false; }
	fs::path root = ProjectRoot( name );
	std::error_code ec;
	if ( !fs::is_directory( root, ec ) ) { err = "project '" + name + "' does not exist"; return false; }
	// Safety: only ever remove a direct child of the projects root.
	if ( root.parent_path() != ProjectsRoot() ) { err = "refusing to delete path outside projects root"; return false; }
	fs::remove_all( root, ec );
	if ( ec ) { err = "cannot delete project: " + ec.message(); return false; }
	return true;
}

ProjectFiles ListProjectFiles( const ProjectInfo &p )
{
	ProjectFiles files;
	std::error_code ec;
	// maps/*.map (base names)
	fs::path mapsDir = p.root / "maps";
	if ( fs::is_directory( mapsDir, ec ) ) {
		for ( const auto &e : fs::directory_iterator( mapsDir, ec ) ) {
			if ( ec ) break;
			if ( e.is_regular_file( ec ) && e.path().extension() == ".map" ) {
				files.maps.push_back( e.path().stem().string() );
			}
		}
	}
	std::sort( files.maps.begin(), files.maps.end() );
	// scripts/*.shader
	fs::path scriptsDir = p.root / "scripts";
	if ( fs::is_directory( scriptsDir, ec ) ) {
		for ( const auto &e : fs::directory_iterator( scriptsDir, ec ) ) {
			if ( ec ) break;
			if ( e.is_regular_file( ec ) && e.path().extension() == ".shader" ) {
				files.shaders.push_back( e.path().filename().string() );
			}
		}
	}
	std::sort( files.shaders.begin(), files.shaders.end() );
	// textures/** (recursive, relative generic paths)
	fs::path texDir = p.root / "textures";
	if ( fs::is_directory( texDir, ec ) ) {
		for ( const auto &e : fs::recursive_directory_iterator( texDir, ec ) ) {
			if ( ec ) break;
			if ( e.is_regular_file( ec ) ) {
				files.textures.push_back( fs::relative( e.path(), texDir, ec ).generic_string() );
			}
		}
	}
	std::sort( files.textures.begin(), files.textures.end() );
	return files;
}

std::string MakeShaderTemplate( const ProjectInfo &p )
{
	std::ostringstream out;
	out << "// authored in qbae level editor - texture surfaces for " << p.name << "\n";
	ProjectFiles files = ListProjectFiles( p );
	if ( files.textures.empty() ) {
		out << "// add textures under textures/, then regenerate\n"
		    << "custom/newtexture\n{\n\tsurfaceparm solid\n}\n";
		return out.str();
	}
	for ( const std::string &rel : files.textures ) {
		fs::path rp( rel );
		std::string stem = rp.stem().string();
		std::string shaderName = rp.parent_path().generic_string();
		if ( !shaderName.empty() ) shaderName += "/";
		shaderName += stem;
		out << shaderName << "\n{\n";
		if ( stem == "clip" ) {
			out << "\tsurfaceparm nodraw\n\tsurfaceparm nonsolid\n\tsurfaceparm playerclip\n";
		} else if ( stem == "nodraw" ) {
			out << "\tsurfaceparm nodraw\n\tsurfaceparm nonsolid\n";
		} else {
			out << "\tsurfaceparm solid\n";
		}
		out << "}\n";
	}
	return out.str();
}
