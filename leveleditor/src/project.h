// qbae level editor projects: source trees under ~/.qbae/projects/<name>/,
// compiled game dirs under ~/.q3a/<name>/ (the fs_game directory).
#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

struct ProjectInfo {
	std::string name;
	fs::path root;
	std::string lastLevel; // .map base name last opened ("" = none)
};

struct ProjectFiles {
	std::vector<std::string> maps;     // base names, no extension, sorted
	std::vector<std::string> textures; // paths relative to textures/, e.g. "custom/floor01.tga"
	std::vector<std::string> shaders;  // paths relative to scripts/, e.g. "custom.shader"
};

fs::path ProjectsRoot();
fs::path ProjectRoot( const std::string &name );
fs::path CompileOutputDir( const std::string &name ); // ~/.q3a/<name>
fs::path ProjectMetaPath( const ProjectInfo &p );
fs::path ProjectMapPath( const ProjectInfo &p, const std::string &levelBase );

std::string HomeDir();

// Names must be a single path component of [A-Za-z0-9_-].
bool IsValidItemName( const std::string &name, std::string &err );
std::string StripKnownSuffix( std::string name, const std::string &suffix );

std::vector<ProjectInfo> ListProjects();
bool ReadProjectMeta( ProjectInfo &p );
bool WriteProjectMeta( const ProjectInfo &p, std::string &err );

bool CreateProject( const std::string &name, ProjectInfo &out, std::string &err );
bool DeleteProject( const std::string &name, std::string &err );

ProjectFiles ListProjectFiles( const ProjectInfo &p );

// One shader block per texture in the project (for Create -> Shader).
std::string MakeShaderTemplate( const ProjectInfo &p );
