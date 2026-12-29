#include "intermediate/instantiation/instantiator.hpp"
#include "intermediate/source_rebase.hpp"

#include <limits>
#include <algorithm>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace intermediate::instantiation {

void combine_hash(usize& seed, usize value) noexcept {
    seed ^= value + static_cast<usize>(0x9e3779b9) + (seed << 6) + (seed >> 2);
}

usize hash_argument(const TemplateArgument& argument) noexcept {
    usize result = static_cast<usize>(argument.kind);
    combine_hash(result, hash_type(argument.type));
    for (u08 byte : argument.value) combine_hash(result, byte);
    combine_hash(result, argument.value.size());
    for (const TemplateArgument& element : argument.elements) combine_hash(result, hash_argument(element));
    combine_hash(result, argument.elements.size());
    if (argument.pointer) combine_hash(result, PointerConstant::Hash{}(*argument.pointer));
    return result;
}

bool CanonicalType::operator==(const CanonicalType& other) const {
    return class_type == other.class_type && pointer_depth == other.pointer_depth && reference_access == other.reference_access && mutable_pointers == other.mutable_pointers;
}

bool TemplateArgument::operator==(const TemplateArgument& other) const {
    return kind == other.kind && type == other.type && value == other.value && elements == other.elements && pointer == other.pointer;
}

usize hash_type(const CanonicalType& type) noexcept {
    usize result = type.class_type ? type.class_type.index() + 1 : 0;
    combine_hash(result, type.pointer_depth);
    combine_hash(result, type.reference_access);
    combine_hash(result, static_cast<usize>(type.mutable_pointers));
    if constexpr (sizeof(usize) < sizeof(u64)) combine_hash(result, static_cast<usize>(type.mutable_pointers >> 32));
    return result;
}

usize InstanceKey::Hash::operator()(const InstanceKey& key) const noexcept {
    usize result = key.declaration.kind ? key.declaration.kind.index() + 1 : 0;
    combine_hash(result, key.declaration.index ? key.declaration.index.index() + 1 : 0);
    combine_hash(result, key.definition_lookup.file ? key.definition_lookup.file.index() + 1 : 0);
    combine_hash(result, key.definition_lookup.offset);
    combine_hash(result, key.usage_lookup.file ? key.usage_lookup.file.index() + 1 : 0);
    combine_hash(result, key.usage_lookup.offset);
    for (const TemplateArgument& argument : key.owner_arguments) combine_hash(result, hash_argument(argument));
    combine_hash(result, key.owner_arguments.size());
    for (const TemplateArgument& argument : key.template_arguments) combine_hash(result, hash_argument(argument));
    combine_hash(result, key.template_arguments.size());
    for (const auto& [name, mut] : key.mutabilities) {
        combine_hash(result, name.index());
        combine_hash(result, mut);
    }
    return result;
}

Instantiator::DependencyCapture::DependencyCapture(Instantiator& instantiator,
    std::vector<InstanceRequest::ID>& dependencies) {
    if (!instantiator.record_edges) return;
    instantiator.dependency_captures.push_back(&dependencies);
    owner = &instantiator;
}
Instantiator::DependencyCapture::~DependencyCapture() {
    if (owner) owner->dependency_captures.pop_back();
}
void Instantiator::observe_dependencies(std::span<const InstanceRequest::ID> dependencies) {
    for (const auto dependency : dependencies) edge(dependency);
}
void Instantiator::edge(InstanceRequest::ID target) {
    if (!record_edges) return;
    const auto record = [&](auto& dependencies) {
        if (std::find(dependencies.begin(), dependencies.end(), target) == dependencies.end())
            dependencies.push_back(target);
    };
    for (auto* capture : dependency_captures) record(*capture);
    if (active) record(instances.at(active.index()).dependencies);
}

std::pair<InstanceRequest::ID, bool> Instantiator::request(InstanceKey key, SourceSpan use_span, std::vector<SourceSpan> formation_context) {
    if (const auto found = by_key.find(key); found != by_key.end()) {
        edge(found->second);
        return {found->second, false};
    }
    if (instances.size() >= std::numeric_limits<u32>::max()) {
        throw std::overflow_error("instantiation request storage exhausted");
    }

    const InstanceRequest::ID id{static_cast<u32>(instances.size() + 1)};
    instances.push_back(InstanceRequest{id, std::move(key), InstanceRequest::State::Queued, active, use_span, std::move(formation_context)});
    by_key.emplace(instances.back().key, id);
    pending.push_back(id);
    edge(id);
    return {id, true};
}

core::Result<void> Instantiator::run(std::span<const InstanceKey> roots, const Processor& process) {
    for (const InstanceKey& root : roots) request(root);

    while (!pending.empty()) {
        const InstanceRequest::ID id = pending.front();
        pending.pop_front();
        if (instances.at(id.index()).state != InstanceRequest::State::Queued) {
            continue;
        }

        instances.at(id.index()).state = InstanceRequest::State::Processing;
        active = id;
        auto result = process(*this, id);
        active = {};
        if (!result) {
            instances.at(id.index()).state = InstanceRequest::State::Failed;
            return std::unexpected(result.error());
        }
        instances.at(id.index()).state = InstanceRequest::State::Complete;
    }
    return {};
}

bool Instantiator::replay(InstanceRequest::ID id, const Processor& process, std::string* rejection) {
    const auto reject = [&](std::string reason) {
        if (rejection) *rejection = std::move(reason);
        return false;
    };
    if (active || !pending.empty() || !id || get(id).state != InstanceRequest::State::Complete)
        return reject("instance not in complete state");
    auto previous = get(id).dependencies;
    const auto count = instances.size();
    instances.at(id.index()).dependencies.clear();
    instances.at(id.index()).state = InstanceRequest::State::Processing;
    active = id;
    auto result = process(*this, id);
    active = {};
    if (!result) return reject("instance lowering: " + result.error().message());
    if (instances.size() != count || !pending.empty()) return reject("instantiation frontier changed");
    auto current = get(id).dependencies;
    const auto less = [](auto a, auto b) { return a.index() < b.index(); };
    std::sort(previous.begin(), previous.end(), less);
    std::sort(current.begin(), current.end(), less);
    if (previous != current) {
        std::vector<InstanceRequest::ID> removed, added;
        std::set_difference(previous.begin(), previous.end(), current.begin(), current.end(), std::back_inserter(removed), less);
        std::set_difference(current.begin(), current.end(), previous.begin(), previous.end(), std::back_inserter(added), less);
        const auto describe = [&](auto& edges) {
            std::string text;
            for (usize index = 0; index < std::min<usize>(edges.size(), 8); ++index) {
                const auto& edge = get(edges[index]);
                text += " #" + std::to_string(edge.id.index() + 1) + ":" +
                    std::to_string(edge.key.declaration.index.index() + 1);
            }
            return text;
        };
        return reject("instance dependency edges changed: removed=" + std::to_string(removed.size()) + describe(removed) +
            ", added=" + std::to_string(added.size()) + describe(added));
    }
    instances.at(id.index()).state = InstanceRequest::State::Complete;
    return true;
}

bool Instantiator::rebase(const SourceRebase& translation) {
    if (active || !pending.empty()) return false;
    by_key.clear();
    for (auto& request:instances) {
        if (!translation.key(request.key) || !translation.span(request.use_span)) return false;
        for (auto& point:request.formation_context) if (!translation.span(point)) return false;
        if (!by_key.emplace(request.key,request.id).second) return false;
    }
    return true;
}

const InstanceRequest& Instantiator::get(InstanceRequest::ID id) const {
    if (!id || id.index() >= instances.size()) {
        throw std::out_of_range("invalid instantiation request identifier");
    }
    return instances[id.index()];
}

const std::vector<InstanceRequest>& Instantiator::requests() const noexcept { return instances; }

} // namespace intermediate::instantiation
