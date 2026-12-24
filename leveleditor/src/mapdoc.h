// Level editor document model: axis-aligned brushes + point entities,
// Quake III .map read/write (box brushes are reconstructed from face
// planes on load; rotated brushes load as their bounding box).
#pragma once

#include <map>
#include <string>
#include <vector>

struct Vec3f {
	float x = 0, y = 0, z = 0;
};

struct Brush {
	Vec3f mn{ 0, 0, 0 };
	Vec3f mx{ 64, 64, 64 };
	std::string texture = "custom/floor01";
	std::string classname; // empty = worldspawn brush
	std::map<std::string, std::string> kv; // brush-entity keys (no classname)
};

struct Entity {
	std::string classname = "info_player_deathmatch";
	Vec3f origin{ 0, 0, 0 };
	std::map<std::string, std::string> kv;
};

struct MapDoc {
	std::vector<Brush> brushes;
	std::vector<Entity> entities;
	std::string name = "demo"; // map base name (no extension)
	std::string filePath;      // .map path if loaded/saved
};

bool SaveMapFile( const MapDoc &doc, const std::string &path, std::string &err );
bool LoadMapFile( MapDoc &doc, const std::string &path, std::string &err );

// Serialized .map text (same bytes SaveMapFile writes); used for dirty checks.
bool SerializeMap( const MapDoc &doc, std::string &out );

// Load a TGA image as RGBA pixels (top-left origin, row-major).
// Supports uncompressed (type 2) and RLE (type 10) true-color 24/32bpp.
bool LoadTGAFile( const std::string &path, int &w, int &h, std::vector<unsigned char> &rgba, std::string &err );

// Simple authored demo arena (room + platform + steps + pillars).
MapDoc MakeDemoMap();

// Procedural textures + shader definitions for the demo/custom set.
bool WriteDemoTextures( const std::string &texturesDir, std::string &err );
bool WriteCustomShader( const std::string &scriptsDir, std::string &err );
