#include "driver/test_evidence.hpp"
#include <catch2/catch_test_macros.hpp>

TEST_CASE("Independent test verdicts are scoped to complete execution and dependency evidence","[daemon][tests]") {
    driver::TestVerdictCache cache;
    auto digest=[](char c){return std::string(64,c);};
    driver::TestEvidence a{digest('a'),"A",digest('1'),"",{},true};
    driver::TestEvidence b{digest('b'),"B",digest('2'),"",{},true};
    driver::TestEvidence shared{digest('c'),"shared",digest('3'),"shared harness",{},false};
    const auto context=digest('f'),first=digest('4'),second=digest('5');
    auto cold=cache.select({a,b,shared},first,context);
    REQUIRE(cold.valid);
    REQUIRE(cold.run.size()==3);
    REQUIRE_FALSE(cache.record(cold,second,context,{{a.identity,true},{b.identity,true},{shared.identity,true}},true));
    REQUIRE_FALSE(cache.record(cold,first,context,{{a.identity,true},{b.identity,true}},true));
    REQUIRE_FALSE(cache.record(cold,first,context,{{a.identity,true},{b.identity,true},{shared.identity,false}},true));
    REQUIRE(cache.record(cold,first,context,{{a.identity,true},{b.identity,true},{shared.identity,true}},true));
    a.dependency_digest=digest('6');
    auto changed=cache.select({a,b,shared},second,context);
    REQUIRE(changed.run==std::vector<std::string>{a.identity,shared.identity});
    REQUIRE(changed.reused==std::vector<std::string>{b.identity});
    REQUIRE_FALSE(cache.record(cold,first,context,{{a.identity,true},{b.identity,true},{shared.identity,true}},true));
    REQUIRE(cache.record(changed,second,context,{{a.identity,true},{shared.identity,true}},true));
    auto context_change=cache.select({a,b,shared},second,digest('e'));
    REQUIRE(context_change.reused.empty());
    REQUIRE(context_change.run.size()==3);
    auto duplicate=cache.select({a,a},second,context);
    REQUIRE_FALSE(duplicate.valid);
    REQUIRE_FALSE(cache.record(duplicate,second,context,{},true));
}
