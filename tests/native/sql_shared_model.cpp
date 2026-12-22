#include "../../native/relational/shared_model.hpp"
#include "../../native/relational/persistence.hpp"
#include <cassert>
#include <stdexcept>
using namespace refpot::relational;
using namespace refpot::foundation;
static void append_to_shared_prefix(Mode mode) {
    Definition s; s.name="s"; s.op="source"; s.width=2;
    Definition alias; alias.name="alias"; alias.op="map"; alias.input="s";
    alias.exprs={{"c0"},{"c1"}};
    Definition f; f.name="f"; f.op="filter"; f.input="alias"; f.column=1; f.cmp="ge"; f.value=0;
    SharedModel m({s,alias,f},{},mode);
    m.apply({{"insert","s",{1,5},0},{"insert","s",{2,5},0}});
    const auto* source=&*m.bag("s").begin();
    const auto* filtered=&*m.bag("f").begin();
    const auto epoch=m.epoch();
    Definition same=f; same.name="same"; same.input="s";
    Definition projected; projected.name="projected"; projected.op="map";
    projected.input="same"; projected.exprs={{"c1"}};
    int callbacks=0;
    auto inspect=[&](const auto& defs,const auto& index,const auto& added) {
        ++callbacks;
        assert(defs.size()==5 && index.at("projected")==4);
        assert(added.size()==2 && added.at("same")==m.bag("f"));
        assert(added.at("projected").at({5})==2);
        assert(m.logical_definitions().size()==3 && m.epoch()==epoch);
    };
    try {
        m.add_definitions({same,projected},[&](const auto& defs,const auto& index,const auto& added) {
            inspect(defs,index,added);
            throw std::runtime_error("refuse append");
        });
        assert(false);
    } catch(const std::runtime_error&) {}
    assert(callbacks==1 && m.epoch()==epoch && m.logical_definitions().size()==3);
    assert(&*m.bag("f").begin()==filtered && &*m.bag("s").begin()==source);
    m.add_definitions({same,projected},inspect);
    assert(callbacks==2 && m.physical_definitions().size()==3);
    assert(&m.bag("same")==&m.bag("f") && &*m.bag("same").begin()==filtered);
    assert(&*m.bag("alias").begin()==source);
    m.apply({{"update","s",{2,-1},0}});
    assert(m.bag("projected").at({5})==1 && m.bag("same").size()==1);
}

int main() {
    append_to_shared_prefix(Mode::Modular);
    append_to_shared_prefix(Mode::Overlay);
    Definition s; s.name="s";s.op="source";s.width=2;
    Definition a;a.name="a";a.op="map";a.input="s";a.exprs={{"c0"},{"c1"}};
    Definition b=a;b.name="b";
    Definition f;f.name="f";f.op="filter";f.input="a";f.column=1;f.cmp="ge";f.value=0;
    SharedModel m({s,a,b,f});
    assert(m.physical_definitions().size()==2);
    assert(m.logical_to_physical().at("a")==m.logical_to_physical().at("b"));
    m.prepare({{"insert","s",{1,4},0}});
    assert(m.bag("a").empty());
    assert(m.preview().at("b").at({1,4})==1);
    assert(m.prepared_changes().at("a").at({1,4})==1);
    m.append({{"insert","s",{2,5},0}});
    auto preview=m.preview(); assert(preview.at("b").size()==2);
    int callbacks=0;
    try { m.commit([&](const auto& d){++callbacks;assert(d.count("a")&&d.count("b"));throw std::runtime_error("reject");}); assert(false); }
    catch(const std::runtime_error&){}
    assert(callbacks==1 && m.bag("a").empty() && m.has_prepared());
    m.rollback(); assert(m.bag("a").empty());
    m.prepare({{"insert","s",{3,7},0}});
    std::map<std::string,Bag> seen;
    m.commit([&](const auto& d){seen=d;});
    assert(seen.at("a").at({3,7})==1 && seen.at("b").at({3,7})==1);
    assert(m.bag("a").at({3,7})==1 && m.bag("b").at({3,7})==1);
    assert(m.logical_definitions().size()==4 && m.logical_definitions()[2].name=="b");
    int visited=0;
    m.prepare({{"insert","s",{8,9},0}});
    const auto expected=m.prepared_changes();
    const auto expected_bytes=refpot::sqlpersistence::encode_delta(expected);
    m.commit_borrowed([&](const auto& d){
        assert(refpot::sqlpersistence::encode_delta_range(d)==expected_bytes);
        std::vector<std::string> names;
        for(const auto& entry:d)names.push_back(entry.first);
        assert((names==std::vector<std::string>{"a","b","f","s"}));
        assert(d.at("a").at({8,9})==1 && d.at("b").at({8,9})==1);
        assert(&d.at("a")==&d.at("b")); ++visited;
    });
    assert(visited==1);
}
