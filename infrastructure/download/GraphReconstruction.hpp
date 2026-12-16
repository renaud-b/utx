#pragma once

#include <algorithm>
#include <cctype>
#include <memory>
#include <optional>
#include <ranges>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "domain/Types.hpp"
#include "domain/graph/GraphElement.hpp"
#include "infrastructure/languages/cpp/CppGenerator.hpp"
#include "infrastructure/languages/css/CssGenerator.hpp"
#include "infrastructure/languages/html/HtmlGenerator.hpp"
#include "infrastructure/languages/go/GoGenerator.hpp"
#include "infrastructure/languages/javascript/JsGenerator.hpp"
#include "infrastructure/languages/markdown/MarkdownGenerator.hpp"

namespace utx::app::infrastructure::download {
    namespace graph = utx::domain::graph;
    namespace app_domain = utx::app::domain;

    // Shared, read-only decoding for both initial download and project pull.
    // The node owns graph state; these helpers reconstruct source bytes locally.
    class GraphReconstruction final {
    private:
        static bool is_numeric_name(const std::string& name) {
            if (name.empty()) return false;
            return std::ranges::all_of(name, [](unsigned char c) { return std::isdigit(c) != 0; });
        }

        static nlohmann::json scalar_from_node(const graph::GraphElement& node) {
            const auto type = node.get_property("value.type");
            const auto value = node.get_property("value");

            if (type == "string") return value;
            if (type == "bool") return value == "true";
            if (type == "int") return value.empty() ? 0 : std::stoll(value);
            if (type == "float") return value.empty() ? 0.0 : std::stod(value);
            if (type == "null") return nullptr;
            return value;
        }

        static nlohmann::json graph_element_to_json(const graph::GraphElement& node) {
            const auto value_type = node.get_property("value.type");
            if (!value_type.empty()) {
                return scalar_from_node(node);
            }

            const auto& children = node.children();
            if (!children.empty()) {
                const bool array_like = std::ranges::all_of(children, [](const auto& child) {
                    return child && is_numeric_name(child->name());
                });

                if (array_like) {
                    std::vector<std::pair<std::size_t, nlohmann::json>> ordered;
                    ordered.reserve(children.size());
                    for (const auto& child : children) {
                        ordered.emplace_back(std::stoull(child->name()), graph_element_to_json(*child));
                    }

                    std::ranges::sort(ordered, [](const auto& a, const auto& b) {
                        return a.first < b.first;
                    });

                    const bool contiguous = std::ranges::all_of(
                        ordered,
                        [expected = std::size_t{0}](const auto& entry) mutable {
                            const bool ok = entry.first == expected;
                            ++expected;
                            return ok;
                        });

                    if (contiguous) {
                        nlohmann::json arr = nlohmann::json::array();
                        for (const auto& [_, value] : ordered) {
                            arr.push_back(value);
                        }
                        return arr;
                    }
                }

                nlohmann::json obj = nlohmann::json::object();
                for (const auto& child : children) {
                    obj[child->name()] = graph_element_to_json(*child);
                }
                return obj;
            }

            nlohmann::json obj = nlohmann::json::object();
            for (const auto& [key, value] : node.properties()) {
                if (key == "id" || key == "name" || key == "parent" || key == "path" ||
                    key == "value" || key == "value.type" || key == "utx.kind") {
                    continue;
                }
                obj[key] = value;
            }
            return obj;
        }

        static std::shared_ptr<const graph::GraphElement> find_child_named(
            const graph::GraphElement& node,
            const std::string& name) {
            const auto& children = node.children();
            const auto it = std::ranges::find_if(children, [&](const auto& child) {
                return child && child->name() == name;
            });
            if (it == children.end()) {
                return nullptr;
            }
            return *it;
        }

        static std::optional<long long> parse_integer_node(const graph::GraphElement& node) {
            const auto value = node.get_property("value");
            if (value.empty()) {
                return std::nullopt;
            }
            try {
                return std::stoll(value);
            } catch (...) {
                return std::nullopt;
            }
        }

        static std::vector<std::shared_ptr<const graph::GraphElement>> ordered_children(
            const graph::GraphElement& node) {
            std::vector<std::shared_ptr<const graph::GraphElement>> children;
            for (const auto& child : node.children()) {
                if (child) {
                    children.push_back(child);
                }
            }
            return children;
        }

        static app_domain::DeployTarget reconstruct_target(const graph::GraphElement& node) {
            app_domain::DeployTarget target;

            if (const auto path = find_child_named(node, "path")) {
                target.path = path->get_property("value");
            }
            if (const auto chain = find_child_named(node, "chain")) {
                target.chain = chain->get_property("value");
            }
            if (const auto kind = find_child_named(node, "kind")) {
                const auto parsed = app_domain::parse_kind(kind->get_property("value"));
                if (!parsed) throw std::runtime_error("Unknown target kind");
                target.kind = *parsed;
            } else {
                throw std::runtime_error("Missing target kind");
            }
            if (const auto last_synced_hash = find_child_named(node, "last_synced_hash")) {
                target.last_synced_hash = last_synced_hash->get_property("value");
            }
            if (const auto labels = find_child_named(node, "genesis_labels")) {
                for (const auto& label_node : ordered_children(*labels)) {
                    if (label_node) {
                        target.genesis_labels.push_back(label_node->get_property("value"));
                    }
                }
            }

            return target;
        }


    public:
        static app_domain::DeployConfig reconstruct_deploy_config(const graph::GraphElement& root) {
            app_domain::DeployConfig config;

            if (const auto version = find_child_named(root, "version")) {
                if (const auto parsed = parse_integer_node(*version)) {
                    config.version = static_cast<int>(*parsed);
                }
            }

            if (config.version != 1) throw std::runtime_error("Unsupported manifest version");
            if (const auto targets = find_child_named(root, "targets")) {
                for (const auto& target_node : ordered_children(*targets)) {
                    if (target_node) {
                        config.targets.push_back(reconstruct_target(*target_node));
                    }
                }
            } else {
                throw std::runtime_error("Missing manifest targets");
            }

            return config;
        }

        static std::string render_target(const std::shared_ptr<graph::GraphElement>& root,
                                         const app_domain::TargetKind kind) {
            if (!root) return {};

            switch (kind) {
                case app_domain::TargetKind::Html: {
                    utx::infra::languages::html::HtmlGenerator gen;
                    gen.visit(root);
                    return gen.get_result();
                }
                case app_domain::TargetKind::Js: {
                    utx::infra::languages::javascript::JsGenerator gen;
                    std::ostringstream oss;
                    gen.convert_node_to_js(*root, oss);
                    return oss.str();
                }
                case app_domain::TargetKind::Css: {
                    utx::infra::languages::css::CssGenerator gen;
                    std::ostringstream oss;
                    gen.convert_node_to_css(*root, oss);
                    return oss.str();
                }
                case app_domain::TargetKind::Markdown: {
                    utx::infra::languages::markdown::MarkdownGenerator gen;
                    gen.visit(root);
                    return gen.get_result();
                }
                case app_domain::TargetKind::Cpp: {
                    utx::infra::languages::cpp::CppGenerator gen;
                    gen.visit(root);
                    return gen.get_result();
                }
                case app_domain::TargetKind::Go: {
                    utx::infra::languages::go::GoGenerator gen;
                    gen.visit(root);
                    return gen.get_result();
                }
                case app_domain::TargetKind::Json:
                    return graph_element_to_json(*root).dump(4);
                case app_domain::TargetKind::Artifact:
                    throw std::runtime_error("Artifact requires byte download");
                case app_domain::TargetKind::Graph:
                case app_domain::TargetKind::Identity:
                default:
                    return root->to_json().dump(4);
            }
        }


    };
}
