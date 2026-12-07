#pragma once

#include "GediProject.h"

#include <string>
#include <vector>

// ═══════════════════════════════════════════════════════════════════════════════
// CMakeImporter
//
// Reads an existing CMakeLists.txt and turns it into a GediProject whose build
// file is that CMakeLists.txt (GediProject::build_file) - gedi builds it with
// cmake and never regenerates it, exactly as MakefileImporter does for make.
//
// The source list does not come from reading the CMakeLists: variables, globs,
// generator expressions and add_subdirectory() make that guesswork. It comes
// from CMake itself, through the File API: a query file is written into the
// build directory, cmake is run once to configure, and the reply - the same
// data an IDE integration uses - names every target with its real sources,
// include directories and defines.
//
//   <build>/.cmake/api/v1/query/client-gedi/query.json    what we ask for
//   <build>/.cmake/api/v1/reply/index-*.json              what cmake answers
//
// Configuring needs a build directory, which the caller supplies (the editor
// asks for one, defaulting to <source>/build). A digest of what was found is
// written there as gedi-cmake-sources.json, so the identified file list can be
// read without going through the File API again.
// ═══════════════════════════════════════════════════════════════════════════════

struct CMakeImportResult {
    bool        ok = false;
    std::string error;

    GediProject project;                 // root = directory of the CMakeLists.txt

    std::string build_dir;               // absolute: where cmake was configured
    std::string sources_json;            // absolute: the digest written there
    std::string cmake_output;            // the configure log, for a failure report
    std::vector<std::string> warnings;
    size_t source_count = 0;             // distinct files across all targets
    size_t target_count = 0;             // targets with at least one source
};

class CMakeImporter {
public:
    // True for a file named CMakeLists.txt, whatever its directory.
    static bool looksLikeCMakeLists(const std::string& path);

    // True when this CMakeLists.txt can be configured on its own: it calls
    // project(). A file in a subdirectory of a larger project usually does not
    // - it is pulled in by add_subdirectory() and leans on variables, targets
    // and toolchain settings the top-level file establishes - and CMake refuses
    // it with "no project() command is present".
    static bool isTopLevel(const std::string& path);

    // The top-level CMakeLists.txt of the project `path` belongs to, or "" when
    // it is already the top one (or nothing above it looks like a project).
    // Walks up the directory tree, prefers the highest ancestor that calls
    // project(), and stops at a repository root so an unrelated CMakeLists.txt
    // further up cannot be mistaken for this project's.
    static std::string findRootCMakeLists(const std::string& path);

    // Where a build directory would go by default: <source dir>/build.
    static std::string defaultBuildDir(const std::string& cmakelists_path);

    // Configure `cmakelists`' directory into `build_dir` and turn CMake's
    // answer into a project. `cmake_exe` is the program to run; the bundled
    // CMake is on PATH as "cmake" by the time the editor is up.
    static CMakeImportResult import(const std::string& cmakelists_path,
                                    const std::string& build_dir,
                                    const std::string& cmake_exe = "cmake");
};
