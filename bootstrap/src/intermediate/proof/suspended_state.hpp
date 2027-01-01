#pragma once

#include "intermediate/proof/state.hpp"
#include <cstdio>
#include <cstdlib>
#include <iterator>

namespace intermediate::proof {

// A suspended interpreter path is never executed while encoded. The baseline
// belongs exclusively to its execute invocation and is immutable once first
// captured. All differing entries, absent keys, and ordered history suffixes
// belong to the individual path; no proof facts or alternatives are joined.
struct SuspendedStatePacket {
    std::shared_ptr<const State> baseline;
    std::vector<Id> regions, symbols, intervals, disjunctions, unary_relations, offsets;
    std::vector<std::pair<Id,Id>> disjoint, less_equal, strict_less;
    std::vector<std::array<u64,6>> expressions;
    usize assumptions{}, requirements{}, effects{};
};

class SuspendedStateStorage {
public:
    explicit SuspendedStateStorage(std::string_view name) : name(name),
        enabled(!std::getenv("CRUCIBLE_DISABLE_SUSPENDED_STATE_PACKING")),
        trace(std::getenv("CRUCIBLE_PROOF_SUSPENDED_STATE_TRACE")) {}
    SuspendedStateStorage(const SuspendedStateStorage&)=delete;
    SuspendedStateStorage& operator=(const SuspendedStateStorage&)=delete;
    ~SuspendedStateStorage() {
        if (trace && (packed_states>=4 || forwarded_states>=4))
            std::fprintf(stderr,"PROOF_SUSPENDED_STATE function=%.*s packed=%zu forwarded=%zu shared_regions=%zu shared_symbols=%zu shared_effects=%zu\n",
                static_cast<int>(name.size()),name.data(),packed_states,forwarded_states,shared_regions,shared_symbols,shared_effects);
    }

    void pack(OutcomeState& path,usize queued) {
        if (path.packet) {++forwarded_states;return;}
        auto& state=path.storage;
        if (!enabled || (!baseline && (queued<3 || state.regions.size()+state.symbols.size()<1024))) return;
        ++packed_states;
        if (!baseline) {
            auto first=std::make_shared<State>();
            first->regions.swap(state.regions);first->symbols.swap(state.symbols);
            first->intervals.swap(state.intervals);first->integer_disjunctions.swap(state.integer_disjunctions);first->unary_scalar_relations.swap(state.unary_scalar_relations);first->pointer_offsets.swap(state.pointer_offsets);
            first->disjoint.swap(state.disjoint);first->less_equal.swap(state.less_equal);
            first->strict_less.swap(state.strict_less);first->integer_expression_values.swap(state.integer_expression_values);
            first->assumptions.swap(state.assumptions);first->requirements.swap(state.requirements);first->effects.swap(state.effects);
            baseline=std::move(first);
            auto packet=std::make_shared<SuspendedStatePacket>();packet->baseline=baseline;
            packet->assumptions=baseline->assumptions.size();packet->requirements=baseline->requirements.size();packet->effects=baseline->effects.size();
            path.packet=std::move(packet);
            return;
        }
        path.packet=encode(state,baseline,&shared_regions,&shared_symbols,&shared_effects);
    }

    static std::shared_ptr<const State> shared_baseline(const OutcomeState& path) {
        return path.packet?path.packet->baseline:nullptr;
    }

    // Finalize a single materialized outcome then return it to its original
    // immutable baseline; forwarded siblings need not be materialized at all.
    static void repack(OutcomeState& path,std::shared_ptr<const State> base) {
        if (base && !path.packet) path.packet=encode(path.storage,std::move(base));
    }

    static void restore(State& state,const SuspendedStatePacket& delta) {
        const auto& base=*delta.baseline;
        restore_table(state.regions,base.regions,delta.regions);
        restore_table(state.symbols,base.symbols,delta.symbols);
        restore_table(state.intervals,base.intervals,delta.intervals);
        restore_table(state.integer_disjunctions,base.integer_disjunctions,delta.disjunctions);
        restore_table(state.unary_scalar_relations,base.unary_scalar_relations,delta.unary_relations);
        restore_table(state.pointer_offsets,base.pointer_offsets,delta.offsets);
        restore_table(state.disjoint,base.disjoint,delta.disjoint);
        restore_table(state.less_equal,base.less_equal,delta.less_equal);
        restore_table(state.strict_less,base.strict_less,delta.strict_less);
        restore_table(state.integer_expression_values,base.integer_expression_values,delta.expressions);
        restore_history(state.assumptions,base.assumptions,delta.assumptions);
        restore_history(state.requirements,base.requirements,delta.requirements);
        restore_history(state.effects,base.effects,delta.effects);
    }

    // The existing call diagnostic stamps an incoming live allocation only
    // if this outcome ended it. For a packed alternative inspect the exact
    // delta first, then the unchanged baseline entry; modify only that entry.
    static void record_call_invalidation(OutcomeState& path,Id id,SourceSpan span) {
        auto found=path.storage.regions.find(id);
        if (found!=path.storage.regions.end()) {
            auto& region=found->second;
            if (region.alive==Liveness::Dead || region.discarded_range) region.invalidating_call=span;
            return;
        }
        if (!path.packet || std::binary_search(path.packet->regions.begin(),path.packet->regions.end(),id)) {
            // Preserve the original State::regions.at missing-key boundary.
            (void)path.get().regions.at(id);return;
        }
        const auto& region=path.packet->baseline->regions.at(id);
        if (region.alive==Liveness::Dead || region.discarded_range) {
            auto actual=region;actual.invalidating_call=span;
            path.storage.regions.emplace(id,std::move(actual));
        }
    }

private:
    static std::shared_ptr<const SuspendedStatePacket> encode(State& state,std::shared_ptr<const State> base,
        usize* shared_regions=nullptr,usize* shared_symbols=nullptr,usize* shared_effects=nullptr) {
        auto packet=std::make_shared<SuspendedStatePacket>();packet->baseline=std::move(base);
        const auto& baseline=*packet->baseline;
        const auto regions=pack_table(state.regions,baseline.regions,packet->regions);
        const auto symbols=pack_table(state.symbols,baseline.symbols,packet->symbols);
        if (shared_regions) *shared_regions+=regions;
        if (shared_symbols) *shared_symbols+=symbols;
        pack_table(state.intervals,baseline.intervals,packet->intervals);
        pack_table(state.integer_disjunctions,baseline.integer_disjunctions,packet->disjunctions);
        pack_table(state.unary_scalar_relations,baseline.unary_scalar_relations,packet->unary_relations);
        pack_table(state.pointer_offsets,baseline.pointer_offsets,packet->offsets);
        pack_table(state.disjoint,baseline.disjoint,packet->disjoint);
        pack_table(state.less_equal,baseline.less_equal,packet->less_equal);
        pack_table(state.strict_less,baseline.strict_less,packet->strict_less);
        pack_table(state.integer_expression_values,baseline.integer_expression_values,packet->expressions);
        packet->assumptions=pack_history(state.assumptions,baseline.assumptions);
        packet->requirements=pack_history(state.requirements,baseline.requirements);
        packet->effects=pack_history(state.effects,baseline.effects);
        if (shared_effects) *shared_effects+=packet->effects;
        return packet;
    }

    template<typename Table>
    static const typename Table::key_type& key(const typename Table::value_type& value) {
        if constexpr(requires { typename Table::mapped_type; }) return value.first;
        else return value;
    }

    template<typename Table>
    static usize pack_table(Table& current,const Table& base,std::vector<typename Table::key_type>& erased) {
        auto at=current.begin();auto prior=base.begin();usize shared=0;
        const auto less=current.key_comp();
        while(at!=current.end() && prior!=base.end()) {
            const auto& a=key<Table>(*at);const auto& b=key<Table>(*prior);
            if (less(a,b)) {++at;continue;}
            if (less(b,a)) {erased.push_back(b);++prior;continue;}
            // Value and Region equality deliberately compare identity of
            // immutable aggregate snapshots, never a weakened proof relation.
            if (*at==*prior) {at=current.erase(at);++shared;}
            else ++at;
            ++prior;
        }
        for (;prior!=base.end();++prior) erased.push_back(key<Table>(*prior));
        return shared;
    }

    template<typename Table>
    static void restore_table(Table& current,const Table& base,const std::vector<typename Table::key_type>& erased) {
        if (base.empty()) return;
        Table full=base;
        for (const auto& id:erased) full.erase(id);
        for (const auto& entry:current) full.erase(key<Table>(entry));
        full.merge(current);current=std::move(full);
    }

    static usize pack_history(std::vector<std::string>& current,const std::vector<std::string>& base) {
        const auto stop=std::mismatch(current.begin(),current.end(),base.begin(),base.end()).first;
        const auto count=static_cast<usize>(stop-current.begin());
        if (count) {
            std::vector<std::string> suffix(std::make_move_iterator(stop),std::make_move_iterator(current.end()));
            current.swap(suffix);
        }
        return count;
    }

    static void restore_history(std::vector<std::string>& current,const std::vector<std::string>& base,usize prefix) {
        if (!prefix) return;
        std::vector<std::string> full;full.reserve(prefix+current.size());
        full.insert(full.end(),base.begin(),base.begin()+prefix);
        full.insert(full.end(),std::make_move_iterator(current.begin()),std::make_move_iterator(current.end()));
        current=std::move(full);
    }

    std::shared_ptr<const State> baseline;
    std::string_view name;
    bool enabled{},trace{};
    usize packed_states{},forwarded_states{},shared_regions{},shared_symbols{},shared_effects{};
};

}
