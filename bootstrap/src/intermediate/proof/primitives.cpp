#include "intermediate/proof/engine.hpp"

#include <charconv>

namespace intermediate::proof {

void Engine::register_primitives() {
    using Kind = frontend::ast::EntitySite::Kind;
    for (const auto& fn : program.functions) {
        if (!fn.id) continue;
        std::map<std::string, const AttributeValue*> attrs;
        for (const auto& a : program.entity_attributes) {
            if (a.entity.kind != Kind::Function || a.entity.declaration.kind != fn.declaration.kind ||
                a.entity.declaration.index != fn.declaration.index) continue;
            const auto& key = program.attribute_values.at(a.key.index());
            if (key.kind != AttributeValue::Kind::String || !key.content.starts_with("state.")) continue;
            if (!attrs.emplace(key.content, a.value ? &program.attribute_values.at(a.value.index()) : nullptr).second)
                fail(a.span, "duplicate primitive contract attribute " + key.content);
        }
        if (attrs.empty()) continue;
        // A trusted state contract may describe an actual foreign primitive,
        // never override the compiler's analysis of a Cinnabar body.
        if (!fn.external || (!fn.native_extern && fn.function_abi != "\"C\"" && fn.function_abi != "\"system\"") || fn.c_variadic)
            fail(fn.span, "trusted state primitive metadata requires a fixed-signature foreign declaration");
        const auto string = [&](const char* name, bool required = true) -> std::string {
            auto at = attrs.find(name);
            if (at == attrs.end()) {
                if (required) fail(fn.span, std::string("missing primitive attribute ") + name);
                return {};
            }
            if (!at->second || at->second->kind != AttributeValue::Kind::String)
                fail(fn.span, std::string("primitive attribute must be a string: ") + name);
            auto value = at->second->content; attrs.erase(at); return value;
        };
        const auto parameter = [&](const char* name, bool required = true) -> std::optional<usize> {
            auto at = attrs.find(name);
            if (at == attrs.end()) {
                if (required) fail(fn.span, std::string("missing primitive parameter index ") + name);
                return {};
            }
            usize index{};
            const auto* value = at->second;
            if (!value || value->kind != AttributeValue::Kind::Number)
                fail(fn.span, std::string("primitive parameter index must be a number: ") + name);
            auto [end,error] = std::from_chars(value->content.data(), value->content.data()+value->content.size(), index);
            if (error != std::errc{} || end != value->content.data()+value->content.size() || index >= fn.parameters.size())
                fail(fn.span, std::string("primitive parameter index out of range: ") + name);
            attrs.erase(at); return index;
        };
        Primitive p;
        const auto operation = string("state.operation");
        if (operation=="terminate") {
            if (builtin(fn.return_type)!=K::kw_void || !fn.parameters.empty() || !attrs.empty())
                fail(fn.span,"termination contract requires an external fn() with void result and no other attributes");
            p.kind=Primitive::Kind::Terminate;
            primitives.emplace(fn.id.index(),std::move(p));
            continue;
        }
        p.family = string("state.family");
        if (p.family.empty()) fail(fn.span, "resource family must not be empty");
        const auto failure = string("state.failure");
        if (operation == "acquire") {
            p.kind = Primitive::Kind::Acquire;
            p.extent_parameter = parameter("state.extent");
            if (!fn.return_type.pointer_depth) fail(fn.span, "acquire primitive must return a pointer");
            if (failure == "null") p.failure = Primitive::FailureKind::Null;
            else if (failure == "minus_one") p.failure = Primitive::FailureKind::MinusOne;
            else if (failure == "none") p.failure = Primitive::FailureKind::None;
            else fail(fn.span, "acquire failure must be null, minus_one or none");
            const auto boolean = [&](const char* name, bool required, bool fallback) {
                auto at=attrs.find(name);
                if (at==attrs.end()) {
                    if (required) fail(fn.span,std::string("missing primitive attribute ")+name);
                    return fallback;
                }
                if (!at->second || at->second->kind!=AttributeValue::Kind::Boolean)
                    fail(fn.span,std::string("primitive attribute must be Boolean: ")+name);
                const bool value=at->second->content=="1" || at->second->content=="true";
                attrs.erase(at); return value;
            };
            p.writable=boolean("state.writable",true,false);
            p.readable=boolean("state.readable",false,true);
            p.nonnull=boolean("state.nonnull",false,p.failure==Primitive::FailureKind::Null);
            if (auto at = attrs.find("state.zero_initialized"); at != attrs.end()) {
                if (!at->second || at->second->kind != AttributeValue::Kind::Boolean)
                    fail(fn.span, "state.zero_initialized must be Boolean");
                p.zero_initialized = at->second->content == "true" || at->second->content == "1";
                attrs.erase(at);
            }
        } else if (operation == "release") {
            p.kind = Primitive::Kind::Release;
            p.address_parameter = *parameter("state.address");
            p.extent_parameter = parameter("state.extent", false);
            if (!fn.parameters[p.address_parameter].type.pointer_depth)
                fail(fn.span, "release address parameter must be a pointer");
            if (failure == "none") {
                if (builtin(fn.return_type) != K::kw_void) fail(fn.span, "infallible release must return void");
                p.failure = Primitive::FailureKind::None;
            } else if (failure == "nonzero") {
                if (builtin(fn.return_type) != K::kw_i32)
                    fail(fn.span, "conditional release requires an i32 success/error status");
                p.failure = Primitive::FailureKind::NonZero;
            } else fail(fn.span, "release failure must be none or nonzero");
        } else fail(fn.span, "unknown state primitive operation");
        if (p.extent_parameter) {
            auto type = fn.parameters[*p.extent_parameter].type;
            if (type.pointer_depth || (builtin(type) != K::kw_usize && builtin(type) != K::kw_u64 &&
                builtin(type) != K::kw_u32)) fail(fn.span, "extent parameter must be an unsigned byte length");
        }
        // Fixed-argument conditions let an annotated foreign primitive
        // express a restricted safe subset (e.g. mmap without MAP_FIXED).
        for (auto at=attrs.begin();at!=attrs.end();) {
            constexpr std::string_view prefix="state.argument.";
            if (!at->first.starts_with(prefix)) fail(fn.span,"unknown primitive contract attribute "+at->first);
            auto text=std::string_view(at->first).substr(prefix.size());
            usize index{};
            const auto [end,error]=std::from_chars(text.data(),text.data()+text.size(),index);
            if (error!=std::errc{} || end!=text.data()+text.size() || index>=fn.parameters.size() || !at->second)
                fail(fn.span,"invalid fixed primitive argument contract");
            Primitive::ArgumentCondition condition{.index=index};
            if (at->second->kind==AttributeValue::Kind::Null && fn.parameters[index].type.pointer_depth)
                condition.null=true;
            else if (at->second->kind==AttributeValue::Kind::Number && !fn.parameters[index].type.pointer_depth) {
                const auto& value=at->second->content;
                const auto [last,ec]=std::from_chars(value.data(),value.data()+value.size(),condition.number);
                if (ec!=std::errc{} || last!=value.data()+value.size()) fail(fn.span,"fixed primitive argument must be a representable integer");
            } else fail(fn.span,"fixed primitive argument type does not match its contract");
            p.conditions.push_back(condition);
            at=attrs.erase(at);
        }
        primitives.emplace(fn.id.index(), std::move(p));
    }
}

void Engine::release(State& state, const Primitive& primitive, const std::vector<Value>& args, SourceSpan span) {
    const auto& pointer = args.at(primitive.address_parameter);
    if (pointer.address.kind != AddressKind::Region || pointer.address.sum_member || !pointer.address.offset.exact() ||
        pointer.address.offset.low != 0)
        fail(span, "release requires the base address of an owned " + primitive.family + " resource");
    auto& region = state.regions.at(pointer.address.region);
    if (region.nullness == Nullness::Null || region.alive == Liveness::Dead)
        fail(span, "release requires a live resource, not a null or dangling address");
    if (region.kind == RegionKind::Parameter && state.infer_requirements && region.parameter) {
        if (!region.family.empty() && region.family != primitive.family)
            fail(span, "incompatible resource release contract for parameter");
        region.family = primitive.family;
        state.require(describe_region(state,pointer.address.region) + " requires ownership of live " + primitive.family,span);
        if (primitive.extent_parameter) state.require(describe_region(state,pointer.address.region) +
            " requires exact release extent supplied by argument " + std::to_string(*primitive.extent_parameter + 1),span);
        for (const auto id : region.possible_releases)
            if (!state.disjoint.contains(pair(id,pointer.address.region))) {
                state.require("distinct allocation identities: " + describe_region(state,id) + " and " +
                    describe_region(state,pointer.address.region),span);
                state.disjoint.insert(pair(id,pointer.address.region));
            }
    } else {
        if (region.kind != RegionKind::Resource || region.alive != Liveness::Live || region.family != primitive.family)
            fail(span, "release requires " + primitive.family + " provenance; got " + describe(state,pointer));
        if (primitive.extent_parameter) {
            const auto& length = args.at(*primitive.extent_parameter);
            const auto extent = state.extent(region);
            auto actual = state.interval(length);
            if (!(region.extent_symbol && region.extent_symbol == length.symbol) &&
                !(extent.exact() && actual.exact() && actual.low == extent.low))
                fail(span, "release length does not prove the entire original mapped region");
        }
    }
    if (region.declared_bytes || !region.objects.empty())
        fail(span,"destroy all placement-constructed objects and discard byte lifetimes before releasing storage");
    invalidate(state,pointer.address.region,span);
}

std::vector<Outcome> Engine::primitive_call(const Function& fn, State state, const std::vector<Value>& args,
    Id caller_frame, SourceSpan span) {
    const auto at = primitives.find(fn.id.index());
    if (at == primitives.end()) return opaque_call(fn,std::move(state),args,caller_frame,span);
    const auto& p = at->second;
    if (p.kind==Primitive::Kind::Terminate) {
        state.effects.push_back("explicit process termination");
        return {{std::move(state),{},true}};
    }
    for (const auto& condition:p.conditions) {
        const auto& value=args.at(condition.index);
        bool proved=false;
        if (condition.null) {
            proved=value.address.kind==AddressKind::Null ||
                (value.address.kind==AddressKind::Region &&
                 state.regions.at(value.address.region).nullness==Nullness::Null &&
                 value.address.offset.exact() && value.address.offset.low==0);
        } else {
            auto current=state.interval(value);
            proved=current.exact() && current.low==condition.number;
        }
        // Do not silently specialize a foreign call whose flags or other
        // externally significant inputs have not been established.
        if (!proved) fail(span,"trusted "+p.family+" primitive requires argument "+
            std::to_string(condition.index+1)+" to be "+(condition.null?"null":std::to_string(condition.number)));
    }
    if (p.kind == Primitive::Kind::Acquire) {
        const auto& length = args.at(*p.extent_parameter);
        auto extent = state.interval(length);
        if (!extent.low_known || extent.low < 0)
            fail(span, "acquisition size is not a proven nonnegative byte count");
        std::vector<Outcome> outcomes;
        if (p.failure != Primitive::FailureKind::None) {
            auto failed = state;
            Value result; result.type = fn.return_type;
            result.address.kind = p.failure == Primitive::FailureKind::Null ? AddressKind::Null : AddressKind::Sentinel;
            failed.assumptions.push_back(p.family + " acquisition failed");
            outcomes.push_back({std::move(failed), result});
        }
        const auto id = state.fresh();
        Region region;
        region.kind = RegionKind::Resource; region.alive = Liveness::Live;
        region.nullness = p.nonnull ? Nullness::NonNull : Nullness::Unknown;
        region.read_only = !p.writable;
        region.readable = p.readable;
        region.owner_frame = caller_frame; region.family = p.family;
        region.extent = extent; region.extent_symbol = length.symbol;
        region.initialized_all = p.zero_initialized;
        state.regions.emplace(id, std::move(region));
        state.effects.push_back("acquire " + describe_region(state,id));
        Value result; result.type = fn.return_type; result.address = {AddressKind::Region,id,{0,0}};
        result = state.remember(result);
        outcomes.push_back({std::move(state), result});
        return outcomes;
    }
    // A failing release does not consume the resource. Still require the
    // release's input contract on both outcomes; copy the pre-release state.
    auto released = state;
    release(released,p,args,span);
    if (p.failure == Primitive::FailureKind::None) return {{std::move(released), {}}};
    // The failed path inherits preconditions, not destruction effects.
    state.requirements = released.requirements;
    state.requirement_origins = released.requirement_origins;
    state.assumptions.push_back(p.family + " release failed");
    Value failed; failed.type = fn.return_type;
    // The trusted nonzero contract does not promise one specific error code.
    // Two disjoint intervals encode negative and positive nonzero outcomes.
    std::vector<Outcome> outcomes;
    auto positive = state;
    failed.range = {1,std::numeric_limits<i32>::max()};
    auto good = positive.remember(failed);
    outcomes.push_back({std::move(positive),good});
    failed.range = {std::numeric_limits<i32>::min(),-1};
    auto bad = state.remember(failed);
    outcomes.push_back({std::move(state),bad});
    Value success; success.type = fn.return_type; success.range = Interval::constant(0);
    success = released.remember(success);
    outcomes.push_back({std::move(released),success});
    return outcomes;
}

} // namespace intermediate::proof
