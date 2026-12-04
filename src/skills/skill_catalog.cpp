#include "ymh/skills/skill_catalog.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "ymh/config/config.hpp"
#include "ymh/execution/errors.hpp"
#include "ymh/skills/frontmatter.hpp"

namespace ymh {
namespace {

std::filesystem::path weakly(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::path result = std::filesystem::weakly_canonical(path, ec);
    return ec ? path.lexically_normal() : result;
}

struct ScanItem {
    std::optional<Skill>          skill;
    std::vector<SkillLoadWarning> warnings;
};

std::string join_reason(const std::filesystem::path& file, std::string_view reason) {
    return file.string() + ": " + std::string{reason};
}

// OpenCode also accepts flat `*.md` skills at the source root. ymh's own roots
// stay directory-only so a stray README cannot become a skill.
bool is_flat_skill_source(SkillSource source) {
    return source == SkillSource::Opencode || source == SkillSource::Claude ||
           source == SkillSource::Agents;
}

struct SkillCandidate {
    std::filesystem::path file;
    std::string           id;
};

std::vector<SkillCandidate> collect_candidates(const std::filesystem::path& base,
                                               SkillSource                  source,
                                               std::vector<ScanItem>&       items) {
    std::vector<SkillCandidate> candidates;
    constexpr int               kMaxDepth = 6;
    std::function<void(const std::filesystem::path&, int)> walk =
        [&](const std::filesystem::path& directory, int depth) {
            std::error_code ec;
            std::vector<std::filesystem::directory_entry> entries;
            std::filesystem::directory_iterator iterator(directory, ec);
            if (ec) {
                items.push_back(ScanItem{
                    std::nullopt,
                    {SkillLoadWarning{directory, "skills directory is unreadable"}}});
                return;
            }
            for (; iterator != std::filesystem::directory_iterator(); iterator.increment(ec)) {
                if (ec) {
                    break;
                }
                entries.push_back(*iterator);
            }
            if (ec) {
                items.push_back(ScanItem{
                    std::nullopt,
                    {SkillLoadWarning{directory, "skills directory is unreadable"}}});
                return;
            }
            std::sort(entries.begin(), entries.end(),
                      [](const std::filesystem::directory_entry& left,
                         const std::filesystem::directory_entry& right) {
                          return left.path().filename().string() <
                                 right.path().filename().string();
                      });
            for (const std::filesystem::directory_entry& entry : entries) {
                std::error_code entry_ec;
                if (entry.is_symlink(entry_ec) || entry_ec) {
                    continue;
                }
                if (entry.is_directory(entry_ec) && !entry_ec) {
                    const std::string name = entry.path().filename().string();
                    if (name.empty() || name.front() == '.' || name == "node_modules") {
                        continue;
                    }
                    const std::filesystem::path marker = entry.path() / "SKILL.md";
                    std::error_code             marker_ec;
                    if (std::filesystem::is_regular_file(marker, marker_ec) && !marker_ec) {
                        candidates.push_back(SkillCandidate{marker, name});
                    } else if (depth < kMaxDepth) {
                        walk(entry.path(), depth + 1);
                    }
                    continue;
                }
                if (!is_flat_skill_source(source) || depth != 0 ||
                    !entry.is_regular_file(entry_ec) || entry_ec) {
                    continue;
                }
                const std::filesystem::path path = entry.path();
                if (path.extension() == ".md" && path.filename() != "SKILL.md") {
                    candidates.push_back(SkillCandidate{path, path.stem().string()});
                }
            }
        };
    walk(base, 0);
    return candidates;
}

std::vector<ScanItem> scan(const std::filesystem::path& root,
                           SkillSource                  source,
                           SkillTrust                   trust,
                           const SkillCatalogConfig&    config,
                           const ExecutionEnvironment*  environment,
                           bool                         workspace_tier) {
    std::vector<ScanItem> items;
    std::error_code       ec;
    const std::filesystem::path base = weakly(root);

    if (workspace_tier && !path_is_within(base, environment->root())) {
        items.push_back(ScanItem{std::nullopt, {SkillLoadWarning{root, "skills root escapes the workspace"}}});
        return items;
    }
    if (!std::filesystem::is_directory(base, ec) || ec) {
        items.push_back(ScanItem{std::nullopt, {SkillLoadWarning{root, "skills root is unavailable"}}});
        return items;
    }

    const std::vector<SkillCandidate> candidates = collect_candidates(base, source, items);

    for (const SkillCandidate& candidate : candidates) {
        std::error_code entry_ec;
        const std::filesystem::path directory = weakly(candidate.file.parent_path());
        if (!path_is_within(directory, base)) {
            items.push_back(ScanItem{std::nullopt,
                                     {SkillLoadWarning{candidate.file,
                                                       "skill directory escapes its root"}}});
            continue;
        }

        std::filesystem::path resolved = candidate.file;
        if (workspace_tier) {
            std::error_code relative_ec;
            const std::filesystem::path relative =
                std::filesystem::relative(candidate.file, environment->root(), relative_ec);
            if (relative_ec) {
                items.push_back(ScanItem{std::nullopt,
                                         {SkillLoadWarning{candidate.file,
                                                           "cannot resolve the skill file"}}});
                continue;
            }
            try {
                resolved = environment->resolve(relative.string());
            } catch (const ToolError&) {
                items.push_back(ScanItem{std::nullopt,
                                         {SkillLoadWarning{candidate.file,
                                                           "skill file escapes the workspace root"}}});
                continue;
            }
        }

        if (!std::filesystem::is_regular_file(resolved, entry_ec) || entry_ec) {
            items.push_back(ScanItem{std::nullopt,
                                     {SkillLoadWarning{candidate.file,
                                                       "skill file is not a regular file"}}});
            continue;
        }
        const std::filesystem::path canonical_file = weakly(resolved);
        if (!path_is_within(canonical_file, base)) {
            items.push_back(ScanItem{std::nullopt,
                                     {SkillLoadWarning{candidate.file,
                                                       "skill file escapes its root"}}});
            continue;
        }

        const std::uintmax_t size = std::filesystem::file_size(canonical_file, entry_ec);
        if (entry_ec) {
            items.push_back(ScanItem{std::nullopt,
                                     {SkillLoadWarning{candidate.file,
                                                       "cannot stat the skill file"}}});
            continue;
        }
        if (size > config.max_skill_bytes) {
            items.push_back(ScanItem{std::nullopt,
                                     {SkillLoadWarning{candidate.file, "exceeds max_skill_bytes"}}});
            continue;
        }

        std::ifstream input(canonical_file, std::ios::binary);
        if (!input) {
            items.push_back(ScanItem{std::nullopt,
                                     {SkillLoadWarning{candidate.file,
                                                       "cannot read the skill file"}}});
            continue;
        }
        const std::string content{std::istreambuf_iterator<char>(input),
                                  std::istreambuf_iterator<char>()};

        FrontmatterResult parsed =
            parse_skill_file(content, candidate.id, config.max_frontmatter_bytes,
                             config.max_description_bytes);
        if (!parsed.error.empty()) {
            items.push_back(
                ScanItem{std::nullopt, {SkillLoadWarning{canonical_file, std::move(parsed.error)}}});
            continue;
        }

        Skill skill;
        skill.meta   = std::move(parsed.meta);
        skill.source = source;
        skill.trust  = trust;
        skill.body   = std::move(parsed.body);
        skill.file   = canonical_file;
        std::vector<SkillLoadWarning> warnings;
        warnings.reserve(parsed.warnings.size());
        for (const std::string& warning : parsed.warnings) {
            warnings.push_back(SkillLoadWarning{canonical_file, warning});
        }
        items.push_back(ScanItem{std::move(skill), std::move(warnings)});
    }
    return items;
}

std::string build_index(const std::vector<const Skill*>& skills, std::size_t max_index_bytes) {
    if (skills.empty()) {
        return {};
    }
    const std::string header =
        "Available skills (load a skill's full instructions with the `skill` tool):\n";
    const auto entry = [](const Skill* skill) {
        std::string line = "- " + skill->meta.name.value;
        if (!skill->meta.argument_hint.empty()) {
            line += " (args: " + skill->meta.argument_hint + ")";
        }
        line += ": " + skill->meta.description;
        line.push_back('\n');
        return line;
    };
    const auto note = [](std::size_t remaining) {
        return "(" + std::to_string(remaining) + " more skills not shown; run /skills)\n";
    };

    std::string out = header;
    std::size_t index = 0;
    for (; index < skills.size(); ++index) {
        const std::string line = entry(skills[index]);
        if (out.size() + line.size() > max_index_bytes) {
            break;
        }
        out += line;
    }
    if (index < skills.size()) {
        std::string trailing = note(skills.size() - index);
        while (index > 0 && out.size() + trailing.size() > max_index_bytes) {
            out.resize(out.size() - entry(skills[index - 1]).size());
            --index;
            trailing = note(skills.size() - index);
        }
        if (out.size() + trailing.size() <= max_index_bytes) {
            out += trailing;
        }
    }
    return out;
}

} // namespace

std::filesystem::path default_skills_root() {
    return default_global_config_path().parent_path() / "skills";
}

SkillCatalog::SkillCatalog(SkillCatalogConfig          config,
                           const ExecutionEnvironment& environment,
                           std::vector<SkillRoot>      roots,
                           Logger&                     logger)
    : config_(config),
      environment_(&environment),
      roots_(std::move(roots)),
      logger_(&logger) {}

void SkillCatalog::discover() {
    all_.clear();
    model_visible_.clear();
    warnings_.clear();
    index_section_.clear();
    if (!config_.enabled) {
        return;
    }

    std::vector<std::pair<std::size_t, Skill>> entries;
    std::map<std::string, std::size_t>         by_name;
    bool                                       workspace_tier_warned = false;
    const auto consider = [&](std::size_t root_index, ScanItem&& item) {
        for (SkillLoadWarning& warning : item.warnings) {
            warnings_.push_back(std::move(warning));
        }
        if (!item.skill.has_value()) {
            return;
        }
        Skill skill = std::move(*item.skill);
        const auto existing = by_name.find(skill.meta.name.value);
        if (existing != by_name.end()) {
            warnings_.push_back(SkillLoadWarning{
                skill.file, "shadowed by " + entries[existing->second].second.file.string()});
            return;
        }
        by_name.emplace(skill.meta.name.value, entries.size());
        entries.emplace_back(root_index, std::move(skill));
    };

    for (std::size_t index = 0; index < roots_.size(); ++index) {
        const SkillRoot& root = roots_[index];
        const bool       workspace_tier = root.trust == SkillTrust::Untrusted;
        if (workspace_tier && !config_.workspace_trusted && !config_.expose_workspace) {
            // One notice for the whole tier, not one per project skill directory.
            if (!workspace_tier_warned) {
                warnings_.push_back(
                    SkillLoadWarning{root.path,
                                     "workspace is not trusted: set skills.expose_workspace to "
                                     "load project skills anyway"});
                workspace_tier_warned = true;
            }
            continue;
        }
        if (!root.path.is_absolute()) {
            warnings_.push_back(SkillLoadWarning{
                root.path,
                "relative " + std::string{skill_source_name(root.source)} + " root: tier disabled"});
            continue;
        }
        // Missing candidate roots are normal: a workspace usually has only one
        // of `.ymh`, `.opencode`, `.claude`, `.agents`. Explicit `[skills].roots`
        // entries are required so a typo is visible.
        const bool optional_root = !root.required;
        if (optional_root) {
            std::error_code exists_ec;
            if (!std::filesystem::exists(root.path, exists_ec) || exists_ec) {
                continue;
            }
        }
        std::vector<ScanItem> items =
            scan(root.path, root.source, root.trust, config_, environment_, workspace_tier);
        for (ScanItem& item : items) {
            consider(index, std::move(item));
        }
    }

    std::sort(entries.begin(), entries.end(),
              [](const std::pair<std::size_t, Skill>& left,
                 const std::pair<std::size_t, Skill>& right) {
                  return std::make_tuple(left.first, left.second.meta.name.value,
                                         left.second.file.string()) <
                         std::make_tuple(right.first, right.second.meta.name.value,
                                         right.second.file.string());
              });

    std::vector<Skill> ordered;
    ordered.reserve(entries.size());
    for (auto& entry : entries) {
        ordered.push_back(std::move(entry.second));
    }

    if (ordered.size() > config_.max_skills) {
        for (std::size_t index = config_.max_skills; index < ordered.size(); ++index) {
            warnings_.push_back(SkillLoadWarning{ordered[index].file, "exceeds max_skills"});
        }
        ordered.resize(config_.max_skills);
    }

    all_ = std::move(ordered);
    model_visible_.reserve(all_.size());
    for (const Skill& skill : all_) {
        // A trusted workspace's project skills are usable by the model; the
        // danger flag additionally exposes them for an untrusted workspace.
        if (skill.trust == SkillTrust::Trusted || config_.workspace_trusted ||
            config_.expose_workspace) {
            model_visible_.push_back(&skill);
        }
    }
    index_section_ = build_index(model_visible_, config_.max_index_bytes);

    if (logger_ != nullptr) {
        for (const SkillLoadWarning& warning : warnings_) {
            logger_->warn(join_reason(warning.file, warning.reason));
        }
    }
}

const Skill* SkillCatalog::find(std::string_view name) const noexcept {
    for (const Skill& skill : all_) {
        if (skill.meta.name.value == name) {
            return &skill;
        }
    }
    return nullptr;
}

const Skill* SkillCatalog::find_model_visible(std::string_view name) const noexcept {
    for (const Skill* skill : model_visible_) {
        if (skill->meta.name.value == name) {
            return skill;
        }
    }
    return nullptr;
}

} // namespace ymh
