#include "../native/relational/foundation.hpp"
#include <cassert>
#include <iostream>
using namespace refpot::foundation;

static void check_logical_count(Mode mode) {
    Definition seed, extra;
    seed.name="seed"; seed.op="source"; seed.width=1;
    extra=seed; extra.name="extra";
    Model original({seed,extra},{},mode);
    original.apply({{"insert","seed",{1}}});
    // Build one tuple of weight 99,999 by binary expansion, then add a
    // separately mutable input. Distinct tuple count cannot enforce the cap.
    std::vector<Definition> additions;
    std::string power="seed", sum;
    auto combine=[&](const std::string& left,const std::string& right) {
        Definition d; d.name="u"+std::to_string(additions.size());
        d.op="union"; d.left=left; d.right=right;
        additions.push_back(d); return d.name;
    };
    for(int bits=99999;bits;bits>>=1) {
        if(bits&1)sum=sum.empty()?power:combine(sum,power);
        if(bits>1)power=combine(power,power);
    }
    const auto result=combine(sum,"extra");
    original.add_definitions(additions);
    original.apply({{"insert","extra",{1}}});
    assert((original.bag(result)==Bag{{{1},100000}}));
    // Moving the derived relation to another slot must move its count too.
    Definition spare=seed; spare.name="spare";
    original.add_source(spare);
    std::vector<Definition> reordered{spare,extra,seed};
    reordered.insert(reordered.end(),additions.begin(),additions.end());
    std::map<std::string,std::string> reuse;
    for(const auto& d:reordered)reuse.emplace(d.name,d.name);
    auto next=original.prepare_reconfigured(reordered,{},reuse);
    next->publish_reconfigured_from(original,reuse);
    for(bool append:{false,true}) {
        bool refused=false;
        try {
            if(append) {
                next->prepare({{"insert","spare",{3}}});
                next->append({{"insert","extra",{2}}});
            } else next->prepare({{"insert","extra",{2}}});
        } catch(const std::length_error& e) {
            refused=std::string(e.what())=="derived row limit exceeded";
        }
        assert(refused && !next->has_prepared());
        assert((next->bag(result)==Bag{{{1},100000}}));
    }
    next->prepare({{"delete","extra",{},1}});
    next->append({{"insert","extra",{1}}});
    assert(next->prepared_changes().at(result).empty());
    next->rollback();
    next->apply({{"delete","extra",{},1}});
    assert((next->bag(result)==Bag{{{1},99999}}));
}

static void check_weighted_repricing(Mode mode) {
    Definition lines,prices,left,right,join,project;
    lines.name="lines";lines.op="source";lines.width=2;
    prices.name="prices";prices.op="source";prices.width=3;
    left.name="items";left.op="map";left.input="lines";left.exprs={{"c1"}};
    right.name="rates";right.op="map";right.input="prices";right.exprs={{"c1"},{"c2"}};
    join.name="priced";join.op="join";join.left="items";join.right="rates";
    project.name="amounts";project.op="map";project.input="priced";project.exprs={{"c2"}};
    Model model({lines,prices,left,right,join,project},{},mode);
    model.apply({{"insert","lines",{1,1}},{"insert","lines",{2,1}},{"insert","lines",{3,2}},
                 {"insert","prices",{1,1,9}},{"insert","prices",{2,1,9}},{"insert","prices",{3,2,3}}});
    const Bag original{{{9},4},{{3},1}};
    assert(model.bag("amounts")==original);
    model.prepare({{"update","prices",{1,1,3}},{"update","prices",{2,1,3}},{"update","prices",{3,2,9}}});
    assert((model.prepared_changes().at("priced")==Bag{
        {{1,1,3},4},{{1,1,9},-4},{{2,2,3},-1},{{2,2,9},1}}));
    assert((model.prepared_changes().at("amounts")==Bag{{{3},3},{{9},-3}}));
    model.append({{"update","prices",{1,1,9}},{"update","prices",{2,1,9}},{"update","prices",{3,2,3}}});
    assert(model.prepared_changes().at("amounts").empty());
    model.commit();
    assert(model.bag("amounts")==original);
    // A right-only statement must use the earlier, still-private left multiplicity.
    model.prepare({{"delete","lines",{},1}});
    model.append({{"update","prices",{1,1,3}}});
    assert((model.preview().at("amounts")==Bag{{{3},2},{{9},1}}));
    // Restore both sides together; cross terms must cancel exactly once.
    model.append({{"insert","lines",{1,1}},{"update","prices",{1,1,9}}});
    assert(model.prepared_changes().at("priced").empty());
    assert(model.prepared_changes().at("amounts").empty());
    model.commit();
    assert(model.bag("amounts")==original);
    model.prepare({{"delete","lines",{},1},{"update","prices",{1,1,3}}});
    assert((model.preview().at("amounts")==Bag{{{3},2},{{9},1}}));
    model.rollback();
    assert(model.bag("amounts")==original);
}

static void check_lookup_budget(Mode mode) {
    Definition line, price;
    line.name="line";line.op="source";line.width=2;
    price=line;price.name="price";
    std::vector<Definition> defs{line,price};
    std::map<std::string,Bag> image;
    for(I i=0;i<1024;++i)image["line"][{i,2}]=1;
    image["price"][{1,1}]=1;
    // Each join would visit 1024 source rows and test two signed effects.
    // All consumers share a column; no line matches the changed price.
    for(int i=0;i<330;++i) {
        Definition d;
        d.name="joined"+std::to_string(i);d.op="join";
        d.left="line";d.left_key=1;d.right="price";d.right_key=0;
        image.emplace(d.name,Bag{});defs.push_back(d);
    }
    Model m(defs,{},std::move(image),mode);
    for(int attempt=0;attempt<2;++attempt) {
        bool refused=false;
        try {m.prepare({{"update","price",{1,3}}});}
        catch(const std::length_error& e){refused=std::string(e.what())=="maintenance work limit exceeded";}
        assert(refused && !m.has_prepared());
        assert((m.bag("price")==Bag{{{1,1},1}}));
    }
}

static void check_modular_replacement() {
    Definition src,values;
    src.name="src";src.op="source";src.width=2;
    values.name="vals";values.op="map";values.input="src";values.exprs={{"c1"}};
    Model m({src,values},{},Mode::Modular);
    m.apply({{"insert","src",{1,7}},{"insert","src",{2,7}},{"insert","src",{3,9}}});
    // Both old keys have negative effects, but one copy of 7 survives.
    m.prepare({{"update","src",{1,5}},{"update","src",{3,5}}});
    assert((m.preview().at("vals")==Bag{{{7},1},{{5},2}}));
    assert(m.candidate_stats().copied_rows==5);
    m.rollback();
    m.prepare({{"update","src",{1,5}},{"update","src",{2,5}},{"update","src",{3,5}}});
    assert((m.preview().at("vals")==Bag{{{5},3}}));
    assert(m.candidate_stats().copied_rows==3); // only the source
    m.append({{"update","src",{1,7}}});
    m.commit();
    assert((m.bag("vals")==Bag{{{7},1},{{5},2}}));
    m.prepare({{"delete","src",{},1},{"delete","src",{},2},{"delete","src",{},3}});
    assert(m.preview().at("vals").empty());
    assert(m.candidate_stats().copied_rows==3);
    m.commit();
    assert(m.bag("vals").empty());
}

int main() {
    check_modular_replacement();
    refpot::model::Definition base;
    base.name="src"; base.op="source"; base.width=2;
    Definition source=base; // preserve existing base-definition construction
    Model model({source},{},Mode::Overlay);
    for (auto mode:{Mode::Overlay,Mode::Modular}) {
        check_logical_count(mode);
        check_weighted_repricing(mode);
        check_lookup_budget(mode);
        Definition a=source,b=source,j;
        a.name="a";b.name="b";
        j.name="j";j.op="join";j.left="a";j.right="b";
        Model keyed({a,b,j},{},mode);
        keyed.apply({{"insert","a",{1,2}}, {"insert","b",{1,3}}});
        keyed.prepare({{"update","a",{1,4}}, {"update","b",{1,5}}},false);
        assert((keyed.preview().at("j")==Bag{{{1,4,1,5},1}}));
        keyed.append({{"delete","a",{},1}, {"update","b",{1,8}}},false);
        assert(keyed.preview().at("j").empty());
        keyed.append({{"insert","a",{1,2}}, {"update","b",{1,3}}},false);
        assert(keyed.prepared_changes().at("j").empty());
        keyed.commit();
        assert((keyed.bag("j")==Bag{{{1,2,1,3},1}}));
    }
    model.apply({{"insert","src",{1,4},0},{"insert","src",{2,9},0}});
    Definition filter;
    filter.name="picked"; filter.op="filter"; filter.input="src";
    filter.width=2; filter.column=1; filter.cmp="lt"; filter.value=2;
    const Row* retained=&model.bag("src").begin()->first;
    model.add_definitions({filter});
    assert(retained==&model.bag("src").begin()->first); // no old row/node copying
    assert(model.bag("picked").empty());

    model.add_required_empty("picked");
    model.prepare({{"update","src",{1,1},0}},false);
    assert(!model.preview().at("picked").empty());
    bool violation=false;
    try { model.commit(); } catch (const std::logic_error&) { violation=true; }
    assert(violation && model.bag("src").size()==2 && model.has_prepared());
    model.append({{"update","src",{1,4},0}},false);
    model.commit();
    assert(model.bag("src").size()==2 && model.bag("picked").empty());

    Definition right_filter;
    right_filter.name="same"; right_filter.op="filter"; right_filter.input="src";
    right_filter.width=2; right_filter.column=0; right_filter.cmp="="; right_filter.right_column=1;
    bool rejected=false;
    try { model.add_definitions({right_filter}); } catch (const std::invalid_argument&) { rejected=true; }
    assert(rejected); // generic foundation comparison spellings remain canonical
    right_filter.cmp="gt";right_filter.column=1;right_filter.right_column=0;
    model.add_definitions({right_filter});
    assert(model.bag("same").size()==2);
    right_filter.right_column=2;
    rejected=false;
    try{Model invalid({source,right_filter},{});}catch(const std::invalid_argument&){rejected=true;}
    assert(rejected); // validate the right-hand column even with no rows
    for(auto mode:{Mode::Overlay,Mode::Modular}) {
        Definition left;left.name="left";left.op="source";left.width=2;
        Definition right=left;right.name="right";
        Definition grouped;grouped.name="grouped";grouped.op="group";grouped.input="right";
        grouped.key=0;grouped.value_column=1;
        Definition keyed;keyed.name="keyed";keyed.op="join";keyed.left="left";keyed.right="grouped";
        keyed.left_key=1;keyed.right_key=0;
        Model grouped_join({left,right,grouped,keyed},{},mode);
        grouped_join.apply({{"insert","right",{7,3},0}});
        grouped_join.prepare({{"update","right",{7,9},0},{"insert","left",{1,7},0}},false);
        assert((grouped_join.preview().at("keyed")==Bag{{{1,7,7,9,1},1}}));
        grouped_join.rollback();
        assert(grouped_join.bag("keyed").empty());
        grouped_join.prepare({{"insert","left",{9,8},0}},false);
        // Both operands change in this statement; the join must see the new
        // group output and account for the cross term exactly once.
        grouped_join.append({{"update","right",{7,9},0},{"insert","left",{1,7},0}},false);
        assert((grouped_join.preview().at("keyed")==Bag{{{1,7,7,9,1},1}}));
        grouped_join.append({{"delete","right",{},7},{"insert","left",{2,7},0}},false);
        assert(grouped_join.preview().at("keyed").empty());
        grouped_join.append({{"insert","right",{7,6},0}},false);
        grouped_join.commit();
        assert((grouped_join.bag("keyed")==Bag{{{1,7,7,6,1},1},{{2,7,7,6,1},1}}));

        Model bounded({left,right},{},mode);
        std::vector<Mutation> batch;
        for(int i=0;i<1001;++i)batch.push_back({"insert","left",{i,0},0});
        bounded.apply(batch);
        Definition join;join.name="joined";join.op="join";join.left="left";join.right="right";join.left_key=1;join.right_key=1;
        bounded.add_definitions({join});
        const auto before=bounded.snapshot();batch.clear();
        for(int i=0;i<1001;++i)batch.push_back({"insert","right",{i,1},0});
        bool exceeded=false;
        try{bounded.apply(batch);}catch(const std::length_error&){exceeded=true;}
        assert(exceeded&&!bounded.has_prepared()&&bounded.snapshot()==before);
    }
    {
        Model catalog({source},{});
        std::vector<Definition> views;
        for(int i=0;i<1023;++i) {
            Definition view;view.name="view"+std::to_string(i);view.op="map";
            view.input="src";view.exprs={{"c0"}};views.push_back(view);
        }
        catalog.add_definitions(views);
        const auto before=catalog.snapshot();
        Definition extra=source;extra.name="extra";
        bool refused=false;
        try{catalog.add_source(extra);}catch(const std::length_error&){refused=true;}
        assert(refused&&catalog.snapshot()==before);
        views.insert(views.begin(),source);views.push_back(extra);
        refused=false;
        try{Model too_many(views,{});}catch(const std::length_error&){refused=true;}
        assert(refused);
    }
    std::cout << "maintenance foundation tests passed\n";
}
