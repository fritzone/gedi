#include "CMakeImporter.h"

#include "ToolchainDetect.h"
#include "nlohmann/json.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

namespace fs = std::filesystem;
using json = nlohmann::json;

// ─────────────────────────────────────────────────────────────────────────────
//  Helpers
// ─────────────────────────────────────────────────────────────────────────────

namespace {

// A path inside the project, written the way GediProject wants it: relative to
// the root, with forward slashes. Anything outside the root stays absolute -
// the model allows "../" but a path on another drive has no relative form.
std::string relativeToRoot(const fs::path& root, const fs::path& p)
{
    std::error_code ec;
    fs::path abs = p.is_absolute() ? p : (root / p);
    abs = abs.lexically_normal();

    fs::path rel = fs::relative(abs, root, ec);
    if (ec || rel.empty()) return abs.generic_string();
    const std::string s = rel.generic_string();
    // fs::relative is happy to climb out of the tree; an absolute path is
    // clearer than a chain of "../.." pointing at another part of the disk.
    if (s.rfind("../../", 0) == 0) return abs.generic_string();
    return s;
}

// The reply file for one of the index's objects, e.g. "codemodel-v2".
fs::path replyFileFor(const fs::path& reply_dir, const json& index,
                      const std::string& kind_prefix)
{
    // The client section is where cmake answers the query we wrote.
    if (index.contains("reply") && index["reply"].is_object()) {
        const json& reply = index["reply"];
        if (reply.contains("client-gedi") && reply["client-gedi"].is_object()) {
            for (const auto& [key, val] : reply["client-gedi"].items()) {
                if (key.rfind(kind_prefix, 0) != 0) continue;
                if (val.is_object() && val.contains("jsonFile"))
                    return reply_dir / val["jsonFile"].get<std::string>();
            }
        }
        // A shared (non-client) object answers just as well.
        for (const auto& [key, val] : reply.items()) {
            if (key.rfind(kind_prefix, 0) != 0) continue;
            if (val.is_object() && val.contains("jsonFile"))
                return reply_dir / val["jsonFile"].get<std::string>();
        }
    }

    // No index entry: take the newest file of that kind lying in the directory.
    std::error_code ec;
    fs::path best;
    fs::file_time_type best_time{};
    for (const auto& e : fs::directory_iterator(reply_dir, ec)) {
        const std::string name = e.path().filename().string();
        if (name.rfind(kind_prefix, 0) != 0) continue;
        const auto t = fs::last_write_time(e.path(), ec);
        if (best.empty() || t > best_time) { best = e.path(); best_time = t; }
    }
    return best;
}

json readJson(const fs::path& p, std::string& error)
{
    std::ifstream in(p);
    if (!in) { error = "cannot read " + p.string(); return json(); }
    try {
        return json::parse(in);
    } catch (const std::exception& e) {
        error = std::string("cannot parse ") + p.filename().string() + ": " + e.what();
        return json();
    }
}

// CMake's target type -> the project model's.
const char* targetType(const std::string& cmake_type)
{
    if (cmake_type == "EXECUTABLE")     return "executable";
    if (cmake_type == "SHARED_LIBRARY") return "shared_library";
    if (cmake_type == "MODULE_LIBRARY") return "shared_library";
    if (cmake_type == "STATIC_LIBRARY") return "static_library";
    if (cmake_type == "OBJECT_LIBRARY") return "static_library";
    return nullptr;     // UTILITY, INTERFACE_LIBRARY: nothing to compile
}

// Only files worth opening in an editor; CMake also lists its own inputs.
bool isSourceLike(const fs::path& p)
{
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    static const std::set<std::string> kept = {
        ".c", ".cc", ".cpp", ".cxx", ".c++", ".m", ".mm",
        ".h", ".hh", ".hpp", ".hxx", ".h++", ".inl", ".ipp", ".tcc",
        ".s", ".asm", ".cu", ".cuh",
    };
    return kept.count(ext) > 0;
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────

namespace {

// A CMakeLists.txt with its comments removed and folded to lower case, so the
// command search below is not fooled by "# project(...)" in a comment or by
// CMake's case-insensitive command names ("Project", "PROJECT").
std::string cmakeCodeOf(const fs::path& p)
{
    std::ifstream in(p);
    if (!in) return {};
    std::string out, line;
    // The interesting commands are at the top of the file; a few hundred lines
    // is plenty and keeps this cheap when it runs over a directory chain.
    for (int n = 0; n < 2000 && std::getline(in, line); ++n) {
        const size_t hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        for (char& c : line) c = (char)std::tolower((unsigned char)c);
        out += line;
        out += '\n';
    }
    return out;
}

// `cmd` called in that code: the name, any blanks, then '('.
bool callsCommand(const std::string& code, const std::string& cmd)
{
    size_t at = 0;
    while ((at = code.find(cmd, at)) != std::string::npos) {
        // Not part of a longer identifier on the left.
        const bool start_ok = at == 0 ||
                              !(std::isalnum((unsigned char)code[at - 1]) || code[at - 1] == '_');
        size_t i = at + cmd.size();
        while (i < code.size() && (code[i] == ' ' || code[i] == '\t')) ++i;
        if (start_ok && i < code.size() && code[i] == '(') return true;
        at += cmd.size();
    }
    return false;
}

}  // namespace

bool CMakeImporter::isTopLevel(const std::string& path)
{
    return callsCommand(cmakeCodeOf(path), "project");
}

std::string CMakeImporter::findRootCMakeLists(const std::string& path)
{
    std::error_code ec;
    const fs::path start = fs::absolute(path, ec).lexically_normal();
    fs::path dir = start.parent_path();

    // Every ancestor that has a CMakeLists.txt of its own, nearest first. The
    // walk stops after a directory that looks like a repository root: a
    // CMakeLists.txt above that belongs to something else.
    std::vector<fs::path> candidates;
    for (int level = 0; level < 12; ++level) {
        const fs::path parent = dir.parent_path();
        if (parent.empty() || parent == dir) break;
        dir = parent;

        const fs::path cand = dir / "CMakeLists.txt";
        if (fs::is_regular_file(cand, ec)) candidates.push_back(cand);

        if (fs::exists(dir / ".git", ec) || fs::exists(dir / ".hg", ec) ||
            fs::exists(dir / ".svn", ec))
            break;
    }
    if (candidates.empty()) return {};

    // The highest one that actually declares a project is the root; failing
    // that, the highest one there is - better than nothing to offer.
    for (auto it = candidates.rbegin(); it != candidates.rend(); ++it)
        if (isTopLevel(it->string())) return it->string();
    return candidates.back().string();
}

bool CMakeImporter::looksLikeCMakeLists(const std::string& path)
{
    std::string name = fs::path(path).filename().string();
    std::transform(name.begin(), name.end(), name.begin(), ::tolower);
    return name == "cmakelists.txt";
}

std::string CMakeImporter::defaultBuildDir(const std::string& cmakelists_path)
{
    return (fs::path(cmakelists_path).parent_path() / "build").lexically_normal().string();
}

CMakeImportResult CMakeImporter::import(const std::string& cmakelists_path,
                                        const std::string& build_dir,
                                        const std::string& cmake_exe)
{
    CMakeImportResult res;

    std::error_code ec;
    const fs::path lists = fs::absolute(cmakelists_path, ec).lexically_normal();
    if (!fs::is_regular_file(lists, ec)) {
        res.error = cmakelists_path + " is not a file.";
        return res;
    }
    const fs::path root  = lists.parent_path();
    const fs::path build = fs::absolute(build_dir.empty() ? defaultBuildDir(cmakelists_path)
                                                          : build_dir, ec).lexically_normal();
    res.build_dir = build.string();

    if (build == root) {
        res.error = "The build directory has to be somewhere other than the project itself.";
        return res;
    }

    fs::create_directories(build, ec);
    if (ec) {
        res.error = "Cannot create the build directory:\n" + build.string() + "\n" + ec.message();
        return res;
    }

    //  Ask CMake for the model, through the File API.
    const fs::path query_dir = build / ".cmake" / "api" / "v1" / "query" / "client-gedi";
    fs::create_directories(query_dir, ec);
    if (ec) {
        res.error = "Cannot write into the build directory:\n" + query_dir.string();
        return res;
    }
    {
        json q;
        q["requests"] = json::array({
            json{{"kind", "codemodel"}, {"version", 2}},
            json{{"kind", "cache"},     {"version", 2}},
        });
        std::ofstream out(query_dir / "query.json", std::ios::binary | std::ios::trunc);
        if (!out) {
            res.error = "Cannot write the CMake query file in\n" + query_dir.string();
            return res;
        }
        out << q.dump(2) << "\n";
    }

    //  Configure. This is the slow part, and the only one that can fail for
    //  reasons that belong to the project rather than to us.
    const std::string args = "-S \"" + root.string() + "\" -B \"" + build.string() + "\"";
    res.cmake_output = toolchain::runOutput(cmake_exe, args);

    const fs::path reply_dir = build / ".cmake" / "api" / "v1" / "reply";
    if (!fs::is_directory(reply_dir, ec)) {
        res.error = "CMake did not configure this project.";
        return res;
    }

    //  Read the answer.
    const fs::path index = replyFileFor(reply_dir, json::object(), "index-");
    json index_json;
    if (!index.empty()) {
        std::string err;
        index_json = readJson(index, err);
        if (!err.empty()) res.warnings.push_back(err);
    }
    const fs::path codemodel_path = replyFileFor(reply_dir, index_json, "codemodel-v2");
    if (codemodel_path.empty()) {
        // The usual reason: this is a subdirectory of a larger project, so
        // CMake had nothing to configure. Say that rather than talk about a
        // code model the user never asked for.
        res.error = isTopLevel(lists.string())
            ? "CMake configured the project but produced no code model."
            : "This CMakeLists.txt has no project() of its own, so CMake has\n"
              "nothing to configure here - it belongs to a larger project.";
        return res;
    }
    std::string err;
    const json codemodel = readJson(codemodel_path, err);
    if (!err.empty()) { res.error = err; return res; }

    //  Turn it into a project.
    GediProject& proj = res.project;
    proj.root         = root.string();
    proj.build_system = "cmake";
    proj.build_file   = lists.filename().string();     // gedi builds it, never rewrites it
    proj.cmake_build_dir = relativeToRoot(root, build);

    if (codemodel.contains("configurations") && codemodel["configurations"].is_array() &&
        !codemodel["configurations"].empty()) {

        const json& conf = codemodel["configurations"][0];
        if (conf.contains("projects") && conf["projects"].is_array() && !conf["projects"].empty() &&
            conf["projects"][0].contains("name"))
            proj.name = conf["projects"][0]["name"].get<std::string>();

        std::set<std::string> all_sources;      // for the count: a file may be in two targets
        std::set<std::string> includes, defines;

        if (conf.contains("targets") && conf["targets"].is_array()) {
            for (const auto& t : conf["targets"]) {
                if (!t.contains("jsonFile")) continue;
                std::string terr;
                const json tj = readJson(reply_dir / t["jsonFile"].get<std::string>(), terr);
                if (!terr.empty()) { res.warnings.push_back(terr); continue; }

                const std::string tname = tj.value("name", std::string());
                const char* type = targetType(tj.value("type", std::string()));
                if (tname.empty() || !type) continue;

                ProjectTarget target(tname);
                target.type = type;

                if (tj.contains("sources") && tj["sources"].is_array()) {
                    for (const auto& s : tj["sources"]) {
                        if (!s.contains("path")) continue;
                        // Generated sources are build products: they may not
                        // exist yet and are nothing to edit.
                        if (s.value("isGenerated", false)) continue;
                        const fs::path sp = s["path"].get<std::string>();
                        if (!isSourceLike(sp)) continue;
                        const std::string rel = relativeToRoot(root, sp);
                        target.sources.push_back(rel);
                        all_sources.insert(rel);
                    }
                }

                // Where this target's headers come from, and what it defines:
                // the same thing the code model gives libclang for navigation.
                if (tj.contains("compileGroups") && tj["compileGroups"].is_array()) {
                    for (const auto& cg : tj["compileGroups"]) {
                        if (cg.contains("includes") && cg["includes"].is_array())
                            for (const auto& i : cg["includes"])
                                if (i.contains("path"))
                                    includes.insert(relativeToRoot(root, i["path"].get<std::string>()));
                        if (cg.contains("defines") && cg["defines"].is_array())
                            for (const auto& d : cg["defines"])
                                if (d.contains("define"))
                                    defines.insert(d["define"].get<std::string>());
                    }
                }

                if (target.sources.empty()) continue;      // nothing to show for it
                proj.targets.push_back(std::move(target));
            }
        }

        proj.include_dirs.assign(includes.begin(), includes.end());
        proj.defines.assign(defines.begin(), defines.end());
        res.source_count = all_sources.size();
        res.target_count = proj.targets.size();
    }

    if (proj.name.empty()) proj.name = root.filename().string();
    if (proj.name.empty()) proj.name = "cmake-project";

    if (proj.targets.empty()) {
        res.error = "CMake reported no buildable target with sources in this project.";
        if (!res.cmake_output.empty()) res.error += "\n\nCMake said:\n" + res.cmake_output;
        return res;
    }

    //  The digest, next to the build it was read from.
    {
        json out;
        out["generated_by"] = "gedi CMakeImporter";
        out["source_dir"]   = root.generic_string();
        out["build_dir"]    = build.generic_string();
        out["project"]      = proj.name;
        out["targets"]      = json::array();
        for (const auto& t : proj.targets) {
            out["targets"].push_back(json{
                { "name",    t.name },
                { "type",    t.type },
                { "sources", t.sources },
            });
        }
        out["include_dirs"] = proj.include_dirs;
        out["defines"]      = proj.defines;

        const fs::path digest = build / "gedi-cmake-sources.json";
        std::ofstream o(digest, std::ios::binary | std::ios::trunc);
        if (o) {
            o << out.dump(4) << "\n";
            res.sources_json = digest.string();
        } else {
            res.warnings.push_back("Could not write " + digest.string());
        }
    }

    res.ok = true;
    return res;
}
