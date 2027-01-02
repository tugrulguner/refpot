#pragma once
#include "operators.hpp"
#include <memory>
#include <optional>
#include <set>

namespace refpot::foundation {
using I = refpot::model::I;
using Row = refpot::model::Row;
using Bag = refpot::model::Bag;
struct Definition : refpot::model::Definition {
    std::optional<std::size_t> right_column;
    Definition()=default;
    Definition(const refpot::model::Definition& base) : refpot::model::Definition(base) {}
};
using Mutation = refpot::model::Mutation;
namespace detail = refpot::model::detail;

enum class Mode { Modular, Overlay };
struct Stats {
    std::uint64_t source_delta_rows=0, derived_nodes=0, rows_visited=0, copied_rows=0;
    std::uint64_t delta_entries=0, publication_row_effects=0, retained_candidate_rows=0;
    std::uint64_t visibility_entries=0, delta_key_copies=0, staged_insert_rows=0;
    std::uint64_t source_lookup_row_copies=0, skipped_work=0;
};

// Volatile single-owner research engine. Both modes share this evaluator and catalog.
// copied_rows counts only full-bag materialization entries, NOT all vector/key copies.
class Model {
    struct Candidate {
        std::map<std::string,std::vector<std::size_t>> routes;
        bool routes_checked=false;
        std::map<std::string, Bag> visible, changes;
        Stats stats;
        std::vector<I> row_counts;
        bool validate=true;
    };
    std::vector<Definition> defs_;
    std::vector<std::string> required_;
    std::map<std::string, std::size_t> index_;
    std::map<std::string, Bag> state_;
    // Counts follow defs_ order, including when the physical graph is rebuilt.
    std::vector<I> row_counts_;
    std::uint64_t epoch_=0;
    Stats stats_;
    Mode mode_;
    bool sources_only_=true;

    mutable std::uint64_t source_mutation_applications_=0, materialized_entries_=0, maintenance_steps_=0;
    std::unique_ptr<Candidate> active_;

    void maintenance_step(Stats& stats,std::size_t count=1,bool visibility=false) const {
        maintenance_steps_+=count;
        if(visibility)stats.visibility_entries+=count;else stats.rows_visited+=count;
        if(stats.rows_visited+stats.visibility_entries+stats.skipped_work>1000000)throw std::length_error("maintenance work limit exceeded");
    }


    static void change(Bag& bag, const Row& row, I amount, Stats& stats) {
        if (amount && !bag.count(row)) ++stats.delta_key_copies;
        detail::change(bag, row, amount);
    }

    // Visit candidate rows in full tuple order. A false callback result stops the scan.
    // Overlay reads merge base and signed effects without a candidate bag allocation.
    template<class F>
    void visible(const Candidate& c, const std::string& name, F fn, Stats* stats=nullptr) const {
        const auto& base=state_.at(name);
        if (mode_==Mode::Modular) {
            auto materialized=c.visible.find(name);
            const auto& bag=materialized==c.visible.end() ? base : materialized->second;
            for (const auto& item:bag) {
                if (stats) maintenance_step(*stats,1,true);
                if (!fn(item.first,item.second)) return;
            }
            return;
        }
        const auto& delta=c.changes.at(name);
        auto a=base.begin(), b=delta.begin();
        while (a!=base.end() || b!=delta.end()) {
            if (b==delta.end() || (a!=base.end() && a->first<b->first)) {
                if (stats) maintenance_step(*stats,1,true);
                if (!fn(a->first,a->second)) return;
                ++a;
            } else if (a==base.end() || b->first<a->first) {
                if (stats) maintenance_step(*stats,1,true);
                if (b->second<0) throw std::logic_error("negative candidate multiplicity");
                if (b->second && !fn(b->first,b->second)) return;
                ++b;
            } else {
                if (stats) maintenance_step(*stats,2,true);
                I count=detail::checked(static_cast<__int128>(a->second)+b->second);
                if (count<0) throw std::logic_error("negative candidate multiplicity");
                if (count && !fn(a->first,count)) return;
                ++a; ++b;
            }
        }
    }

    // Source keys are indexed in both modes. At most an old and a new tuple per key
    // survive in a canonical source delta. Return a pointer only until the next change.
    const Row* source_row(const Candidate& c, const std::string& name, I key) const {
        const auto& base=state_.at(name);
        if (mode_==Mode::Modular) {
            auto v=c.visible.find(name);
            const auto& bag=v==c.visible.end()?base:v->second;
            auto p=bag.lower_bound(Row{key});
            return p!=bag.end() && p->first[0]==key ? &p->first : nullptr;
        }
        const auto& delta=c.changes.at(name);
        for (auto p=delta.lower_bound(Row{key}); p!=delta.end() && p->first[0]==key; ++p)
            if (p->second>0) return &p->first;
        auto p=base.lower_bound(Row{key});
        if (p==base.end() || p->first[0]!=key) return nullptr;
        auto d=delta.find(p->first);
        if (d!=delta.end() && p->second+d->second==0) return nullptr;
        return &p->first;
    }

    // One cache shared across physical joins. Pointers borrow committed source
    // nodes only; staged left changes must use the candidate-visible scan.
    struct Lookup {
        std::string source;
        std::size_t column;
        std::vector<const Row*> rows;
    };
    mutable std::unique_ptr<Lookup> lookup_;
    mutable const Definition* pending_probe_=nullptr;

    template<class F>
    bool probe_left(Candidate& c,const Definition& d,const Bag& right,F& pair) const {
        if(!d.left_key||d.right_key||right.size()>2)return false;
        const auto& base=state_.at(d.left);
        if(base.size()<32||!c.changes.at(d.left).empty()||defs_.at(index_.at(d.left)).op!="source"||
           defs_.at(index_.at(d.right)).op!="source")return false;
        const I key=right.begin()->first[0];
        if(right.rbegin()->first[0]!=key)return false;
        if(!lookup_||lookup_->source!=d.left||lookup_->column!=d.left_key) {
            // A single probe between source writes cannot amortize sorting.
            if(!pending_probe_||pending_probe_->left!=d.left||pending_probe_->left_key!=d.left_key){
                pending_probe_=&d;return false;
            }
            // Populate during the ordinary scan; never charge an extra pass.
            auto next=std::make_unique<Lookup>();
            next->source=d.left;next->column=d.left_key;
            next->rows.reserve(base.size());
            for(const auto& row:base) {
                maintenance_step(c.stats,1,true);
                next->rows.push_back(&row.first);
                for(const auto& x:right)pair(row.first,row.second,x.first,x.second);
            }
            std::sort(next->rows.begin(),next->rows.end(),[&](const Row* a,const Row* b){
                if((*a)[d.left_key]!=(*b)[d.left_key])return (*a)[d.left_key]<(*b)[d.left_key];
                return a->front()<b->front();
            });
            lookup_=std::move(next);pending_probe_=nullptr;
            return true;
        }
        // Keep admission independent of cache warmth. Near the work limit use
        // the ordinary scan to preserve the first failure and its timing.
        const auto cost=base.size()*(1+right.size());
        if(c.stats.rows_visited+c.stats.visibility_entries+c.stats.skipped_work+cost>1000000)return false;
        const auto& rows=lookup_->rows;
        auto it=std::lower_bound(rows.begin(),rows.end(),key,[&](const Row* row,I k){return (*row)[d.left_key]<k;});
        auto skipped=cost;
        for(;it!=rows.end()&&(**it)[d.left_key]==key;++it) {
            maintenance_step(c.stats,1,true);
            for(const auto& x:right)pair(**it,1,x.first,x.second);
            skipped-=1+right.size();
        }
        c.stats.skipped_work+=skipped;
        return true;
    }
    Bag& materialize(Candidate& c, const std::string& name) const {
        auto p=c.visible.find(name);
        if (p==c.visible.end()) {
            p=c.visible.emplace(name,state_.at(name)).first;
            c.stats.copied_rows+=p->second.size();
            materialized_entries_+=p->second.size();
        }
        return p->second;
    }

    void stage(Candidate& c, const std::vector<Mutation>& mutations,
               std::map<std::string,Bag>* statement_delta=nullptr) const {
        for (const auto& m:mutations) {
            ++source_mutation_applications_;
            auto p=index_.find(m.table);
            if (p==index_.end()) throw std::invalid_argument("unknown mutation table");
            const auto& definition=defs_[p->second];
            if (definition.op!="source") throw std::invalid_argument("derived relation is read-only");
            bool writing=m.op=="insert" || m.op=="update";
            if (!writing && m.op!="delete") throw std::invalid_argument("unknown mutation operation");
            if (writing && m.row.size()!=definition.width) throw std::invalid_argument("source row width mismatch");
            I key=writing?m.row[0]:m.key;
            const Row* old=source_row(c,m.table,key);
            if (m.op=="insert" && old) throw std::invalid_argument("duplicate source primary key");
            if (m.op!="insert" && !old) throw std::invalid_argument("missing source primary key");
            // Count the matched mutation, but avoid retracting and reinserting
            // the same visible tuple. Keep the source in append routing even
            // when the statement has no net effects.
            if (old && writing && *old == m.row) {
                if (statement_delta) statement_delta->try_emplace(m.table);
                continue;
            }
            // Copy before editing delta: old may point at a delta node about to disappear.
            Row previous;
            if (old) { previous=*old; ++c.stats.source_lookup_row_copies; }
            Bag* bag=mode_==Mode::Modular?&materialize(c,m.table):nullptr;
            auto& delta=c.changes.at(m.table);
            if (old) {
                change(delta,previous,-1,c.stats);
                c.row_counts[p->second]=detail::checked(static_cast<__int128>(c.row_counts[p->second])-1);
                if (statement_delta) change((*statement_delta)[m.table],previous,-1,c.stats);
                if (bag) bag->erase(previous);
            }
            if (writing) {
                change(delta,m.row,1,c.stats);
                c.row_counts[p->second]=detail::checked(static_cast<__int128>(c.row_counts[p->second])+1);
                if (statement_delta) change((*statement_delta)[m.table],m.row,1,c.stats);
                if (bag) bag->emplace(m.row,1);
            }
        }
    }

    // Emit the exact old/new join effects without a cross-product accumulator.
    template<class Add>
    bool stream_join_change(Candidate& c,const Definition& d,const Bag& dl,const Bag& dr,Add add) const {
        // The existing right-side lookup already handles left-only changes.
        // Right changes otherwise scan the left side of the join.
        if(dr.empty()||d.left_key!=0||d.right_key!=0||!has_leading_key(d.left)||!has_leading_key(d.right))return false;
        auto a=dl.begin(),b=dr.begin();
        Row old,newer;
        while(a!=dl.end()||b!=dr.end()) {
            const I k=b==dr.end()||(a!=dl.end()&&a->first[0]<b->first[0])?a->first[0]:b->first[0];
            auto previous=[&](auto& it,const auto& end,const Row* latest){
                if(it==end||it->first[0]!=k)return latest;
                const Row* prior=nullptr;
                while(it!=end&&it->first[0]==k){maintenance_step(c.stats);if(it->second<0)prior=&it->first;++it;}
                return prior;
            };
            const auto* x=source_row(c,d.left,k); const auto* y=source_row(c,d.right,k);
            maintenance_step(c.stats,2,true);
            const auto* px=previous(a,dl.end(),x); const auto* py=previous(b,dr.end(),y);
            // Distinct keys are disjoint, so a wide cross-product accumulator is unnecessary.
            auto join=[](Row& row,const Row* l,const Row* r){
                row.clear(); if(l&&r){row.insert(row.end(),l->begin(),l->end());row.insert(row.end(),r->begin(),r->end());}
            };
            join(old,px,py);join(newer,x,y);
            if(old!=newer){if(!old.empty())add(old,-1);if(!newer.empty())add(newer,1);}
        }
        return true;
    }
    // A statement bag is bounded on each insertion. The cumulative bag may
    // transiently exceed the limit until all cancellations have been applied.
    static void accumulate_delta(Bag& out,const Row& row,I count,Stats& stats,bool statement) {
        if(!count)return;
        auto pos=out.empty()||out.rbegin()->first<row?out.end():out.lower_bound(row);
        if(pos==out.end()||row<pos->first) {
            if(statement&&out.size()>=200000)throw std::length_error("derived delta limit exceeded");
            out.emplace_hint(pos,row,count);
            ++stats.delta_key_copies;
        } else {
            pos->second=detail::checked(static_cast<__int128>(pos->second)+count);
            if(!pos->second)out.erase(pos);
        }
    }

    Bag derive_statement(Candidate& c, const Definition& d,
                         const std::map<std::string,Bag>& statement_delta) const {
        const auto& local=[&](const std::string& name)->const Bag& {
            static const Bag empty;
            auto p=statement_delta.find(name);
            return p==statement_delta.end()?empty:p->second;
        };
        const bool binary=d.op=="join"||d.op=="anti"||d.op=="union";
        const bool touched=binary?(!local(d.left).empty()||!local(d.right).empty()):!local(d.input).empty();
        if(!touched)return {};
        Bag out;
        auto add=[&](const Row& row,I count) {accumulate_delta(out,row,count,c.stats,true);};
        if(d.op=="map") {
            for(const auto& x:local(d.input)) {
                maintenance_step(c.stats);Row row;row.reserve(d.exprs.size());
                for(const auto& expression:d.exprs)row.push_back(detail::eval(expression,x.first));
                add(row,x.second);
            }
        } else if(d.op=="filter") {
            auto predicate=relational::BoundPredicate::bind(d.column,d.cmp,d.value);
            predicate.right_column=d.right_column;
            for(const auto& x:local(d.input)){maintenance_step(c.stats);if(predicate.matches(x.first))add(x.first,x.second);}
        } else if(d.op=="union") {
            for(const auto& name:{d.left,d.right})for(const auto& x:local(name)){maintenance_step(c.stats);add(x.first,x.second);}
        } else if(d.op=="join") {
            if(!stream_join_change(c,d,local(d.left),local(d.right),add)) {
                // Earlier statements can have changed the left input. Only this
                // statement's delta matters: with no dL, each full tuple comes
                // from one visible left row paired with one signed right row.
                const bool single_term=local(d.left).empty();
                std::map<Row,__int128> wide;
                auto pair=[&](const Row& a,I ac,const Row& b,I bc) {
                    maintenance_step(c.stats);
                    if(a[d.left_key]==b[d.right_key]) {
                        Row row;row.reserve(a.size()+b.size());
                        row.insert(row.end(),a.begin(),a.end());row.insert(row.end(),b.begin(),b.end());
                        if(single_term){add(row,detail::checked(static_cast<__int128>(ac)*bc));return;}
                        if(!wide.count(row)&&wide.size()>=200000)throw std::length_error("derived delta limit exceeded");
                        wide[row]+=static_cast<__int128>(ac)*bc;
                    }
                };
                // dL*newR + newL*dR - dL*dR: uses current candidate inputs,
                // including simultaneous deletion and self-join cross terms exactly once.
                const auto& left_delta=local(d.left);
                if(!left_delta.empty()) {
                    const auto& right=defs_.at(index_.at(d.right));
                    // Only sources and groups guarantee a single unit-weight row per
                    // column-zero key. Look up newR, not just the committed right bag.
                    if(d.right_key==0&&(right.op=="source"||right.op=="group")) {
                        for(const auto& a:left_delta) {
                            maintenance_step(c.stats,1,true); // One lookup, not each tree comparison.
                            if(const Row* b=source_row(c,d.right,a.first[d.left_key]))
                                pair(a.first,a.second,*b,1);
                        }
                    } else {
                        for(const auto& a:left_delta)visible(c,d.right,[&](const Row& b,I bc){pair(a.first,a.second,b,bc);return true;},&c.stats);
                    }
                }
                if(!local(d.right).empty()&&!probe_left(c,d,local(d.right),pair))visible(c,d.left,[&](const Row& a,I ac){for(const auto& b:local(d.right))pair(a,ac,b.first,b.second);return true;},&c.stats);
                for(const auto& a:local(d.left))for(const auto& b:local(d.right))pair(a.first,-a.second,b.first,b.second);
                for(const auto& x:wide)add(x.first,detail::checked(x.second));
            }
        } else if(d.op=="group") {
            struct Effect { __int128 sum=0,count=0; };
            std::map<I,Effect> effects;
            for(const auto& x:local(d.input)) {
                maintenance_step(c.stats);
                auto& effect=effects[x.first[d.key]];
                effect.sum+=static_cast<__int128>(x.first[d.value_column])*x.second;
                effect.count+=x.second;
            }
            for(const auto& entry:effects) {
                maintenance_step(c.stats);
                const I key=entry.first;
                // Group output is uniquely keyed in column zero, just like a source.
                const Row* prior=source_row(c,d.name,key);
                const __int128 count=(prior?(*prior)[2]:0)+entry.second.count;
                const __int128 sum=(prior?(*prior)[1]:0)+entry.second.sum;
                if(prior)add(*prior,-1);
                if(count<0)throw std::logic_error("negative aggregate count");
                if(count)add({key,detail::checked(sum),detail::checked(count)},1);
            }
        } else if(d.op=="anti") {
            std::set<I> keys;
            for(const auto& x:local(d.left)){maintenance_step(c.stats);keys.insert(x.first[d.left_key]);}
            for(const auto& x:local(d.right)){maintenance_step(c.stats);keys.insert(x.first[d.right_key]);}
            // The output still holds the pre-statement candidate here. Replace
            // only affected keys; no reconstruction from surviving input rows.
            visible(c,d.name,[&](const Row& row,I count) {
                if(keys.count(row[d.left_key]))add(row,-count);
                return true;
            },&c.stats);
            if(d.right_key==0&&defs_.at(index_.at(d.right)).op=="source") {
                // Old output was removed using all affected keys. Keep only
                // keys absent from the statement's new right-hand input.
                for(auto key=keys.begin();key!=keys.end();) {
                    maintenance_step(c.stats,1,true);
                    if(source_row(c,d.right,*key))key=keys.erase(key);
                    else ++key;
                }
                if(!keys.empty())visible(c,d.left,[&](const Row& row,I count) {
                    if(keys.count(row[d.left_key]))add(row,count);
                    return true;
                },&c.stats);
            } else {
                std::set<I> present;
                visible(c,d.right,[&](const Row& row,I) {
                    if(keys.count(row[d.right_key]))present.insert(row[d.right_key]);
                    return true;
                },&c.stats);
                visible(c,d.left,[&](const Row& row,I count) {
                    const I key=row[d.left_key];
                    if(keys.count(key)&&!present.count(key))add(row,count);
                    return true;
                },&c.stats);
            }
        }
        __int128 row_change=0;
        auto& canonical_delta=c.changes.at(d.name);
        for(const auto& x:out) {
            maintenance_step(c.stats);
            auto p=canonical_delta.find(x.first);
            I canonical=detail::checked(static_cast<__int128>(p==canonical_delta.end()?0:p->second)+x.second);
            auto base=state_.at(d.name).find(x.first);
            I current=detail::checked(static_cast<__int128>(base==state_.at(d.name).end()?0:base->second)+canonical);
            if(current<0)throw std::logic_error("negative derived multiplicity statement check: "+d.name);
            row_change+=x.second;
        }
        auto& count=c.row_counts.at(index_.at(d.name));
        const __int128 final_rows=static_cast<__int128>(count)+row_change;
        if(final_rows<0||final_rows>100000)throw std::length_error("derived row limit exceeded");
        for(const auto& x:out) {maintenance_step(c.stats);accumulate_delta(canonical_delta,x.first,x.second,c.stats,false);}
        if(canonical_delta.size()>200000)throw std::length_error("derived delta limit exceeded");
        count=static_cast<I>(final_rows);
        if(mode_==Mode::Modular&&!out.empty()) {
            Bag& target=materialize(c,d.name);
            for(const auto& x:out)detail::add(target,x.first,x.second);
        }
        ++c.stats.derived_nodes;
        return out;
    }

    void derive(Candidate& c, const Definition& d) const {
        auto delta=[&](const std::string& name)->const Bag& { return c.changes.at(name); };
        bool binary=d.op=="join" || d.op=="anti" || d.op=="union";
        bool touched=binary?(!delta(d.left).empty() || !delta(d.right).empty()):!delta(d.input).empty();
        if (!touched) return;
        Bag out;
        const auto& prior=state_.at(d.name);
        auto add=[&](const Row& row,I count) {accumulate_delta(out,row,count,c.stats,true);};
        if (d.op=="map") {
            for (const auto& x:delta(d.input)) {
                maintenance_step(c.stats);
                Row row; row.reserve(d.exprs.size());
                for (const auto& expression:d.exprs) row.push_back(detail::eval(expression,x.first));
                add(row,x.second);
            }
        } else if (d.op=="filter") {
            auto predicate=relational::BoundPredicate::bind(d.column,d.cmp,d.value);
            predicate.right_column=d.right_column;
            for (const auto& x:delta(d.input)) {
                maintenance_step(c.stats);
                if (predicate.matches(x.first)) add(x.first,x.second);
            }
        } else if (d.op=="union") {
            for (const auto& x:delta(d.left)) { maintenance_step(c.stats); add(x.first,x.second); }
            for (const auto& x:delta(d.right)) { maintenance_step(c.stats); add(x.first,x.second); }
        } else if (d.op=="join") {
            if(!stream_join_change(c,d,delta(d.left),delta(d.right),add)) {
                // With an unchanged left input each full concatenated tuple comes
                // from one pair. There is no second join term to cancel against.
                const bool single_term=delta(d.left).empty();
                std::map<Row,__int128> wide;
                auto pair=[&](const Row& a,I ac,const Row& b,I bc) {
                    maintenance_step(c.stats);
                    if (a[d.left_key]==b[d.right_key]) {
                        Row row;row.reserve(a.size()+b.size());
                        row.insert(row.end(),a.begin(),a.end());row.insert(row.end(),b.begin(),b.end());
                        if(single_term){add(row,detail::checked(static_cast<__int128>(ac)*bc));return;}
                        if(!wide.count(row)&&wide.size()>=200000)throw std::length_error("derived delta limit exceeded");
                        wide[row]+=static_cast<__int128>(ac)*bc;
                    }
                };
                // delta_left * old_right + new_left * delta_right includes cross terms once.
                if (!delta(d.left).empty()) {
                    const auto& right=defs_.at(index_.at(d.right));
                    const auto& old_right=state_.at(d.right);
                    // Use committed rows here, even if the right candidate has changed.
                    if (d.right_key==0&&(right.op=="source"||right.op=="group")) {
                        Row key(1);
                        for (const auto& a:delta(d.left)) {
                            maintenance_step(c.stats,1,true);
                            key[0]=a.first[d.left_key];
                            const auto b=old_right.lower_bound(key);
                            if (b!=old_right.end()&&b->first[0]==key[0])
                                pair(a.first,a.second,b->first,b->second);
                        }
                    } else {
                        for (const auto& a:delta(d.left))
                            for (const auto& b:old_right) pair(a.first,a.second,b.first,b.second);
                    }
                }
                // Avoid scanning new_left when delta_right is empty, in both modes.
                if (!delta(d.right).empty()&&!probe_left(c,d,delta(d.right),pair)) visible(c,d.left,[&](const Row& a,I ac) {
                    for (const auto& b:delta(d.right)) pair(a,ac,b.first,b.second);
                    return true;
                },&c.stats);
                for (const auto& x:wide) add(x.first,detail::checked(x.second));
            }
        } else if (d.op=="group") {
            struct Effect { __int128 sum=0,count=0; };
            std::map<I,Effect> effects;
            for (const auto& x:delta(d.input)) {
                maintenance_step(c.stats);
                auto& effect=effects[x.first[d.key]];
                effect.sum+=static_cast<__int128>(x.first[d.value_column])*x.second;
                effect.count+=x.second;
            }
            Row lookup(1);
            for (const auto& entry:effects) {
                maintenance_step(c.stats,1,true);
                const I key=entry.first;
                lookup[0]=key;
                const auto it=prior.lower_bound(lookup);
                const Row* old=it!=prior.end()&&it->first[0]==key?&it->first:nullptr;
                const __int128 count=(old?(*old)[2]:0)+entry.second.count;
                const __int128 sum=(old?(*old)[1]:0)+entry.second.sum;
                if (old) add(*old,-1);
                if (count<0) throw std::logic_error("negative aggregate count");
                if (count) add({key,detail::checked(sum),detail::checked(count)},1);
            }
        } else if (d.op=="anti") {
            std::set<I> keys;
            for (const auto& x:delta(d.left)) { maintenance_step(c.stats); keys.insert(x.first[d.left_key]); }
            for (const auto& x:delta(d.right)) { maintenance_step(c.stats); keys.insert(x.first[d.right_key]); }
            for (I key:keys) {
                for (const auto& x:prior) {
                    maintenance_step(c.stats);
                    if (x.first[d.left_key]==key) add(x.first,-x.second);
                }
                bool present=false;
                visible(c,d.right,[&](const Row& row,I) {
                    maintenance_step(c.stats);
                    present=row[d.right_key]==key;
                    return !present;
                },&c.stats);
                if (!present) visible(c,d.left,[&](const Row& row,I count) {
                    maintenance_step(c.stats);
                    if (row[d.left_key]==key) add(row,count);
                    return true;
                },&c.stats);
            }
        }
        // Check logical rows, not just distinct tuples, before any consumer/publication.
        // First preparation visits each derived node once in dependency order.
        // Its candidate count still holds the committed logical multiplicity.
        auto& logical_rows=c.row_counts.at(index_.at(d.name));
        __int128 rows=logical_rows;
        std::size_t removed=0;
        for (const auto& x:out) {
            maintenance_step(c.stats);rows+=x.second;
            auto old=prior.find(x.first);
            I count=detail::checked(static_cast<__int128>(old==prior.end()?0:old->second)+x.second);
            if (count<0) throw std::logic_error("negative derived multiplicity");
            if(!count&&old!=prior.end())++removed;
        }
        if(rows<0||rows>100000)throw std::length_error("derived row limit exceeded");
        logical_rows=static_cast<I>(rows);
        if (mode_==Mode::Modular && !out.empty()) {
            // Every distinct old tuple must reach zero, including all copies
            // of weighted rows. The positive effects are then the entire bag.
            if(removed==prior.size()) {
                auto& bag=c.visible.try_emplace(d.name).first->second;
                for(const auto& x:out)if(x.second>0)bag.emplace_hint(bag.end(),x.first,x.second);
            } else {
                Bag& bag=materialize(c,d.name);
                for(const auto& x:out)detail::add(bag,x.first,x.second);
            }
        }
        c.changes.at(d.name)=std::move(out);
        ++c.stats.derived_nodes;
    }

    // An append with one changed source can follow its unary descendants in
    // definition order. Keep the ordinary evaluator for converging graphs.
    void prepare_routes(Candidate& c) const {
        c.routes_checked=true;
        std::size_t sources=0;
        for(const auto& d:defs_) {
            if(d.op=="source")++sources;
            else if(d.op!="map"&&d.op!="filter"&&d.op!="group")return;
        }
        if(sources<2)return;
        std::vector<std::vector<std::size_t>*> route;
        route.reserve(defs_.size());
        for(std::size_t i=0;i<defs_.size();++i) {
            const auto& d=defs_[i];
            if(d.op=="source")route.push_back(&c.routes[d.name]);
            else {
                auto* branch=route.at(index_.at(d.input));
                branch->push_back(i);
                route.push_back(branch);
            }
        }
    }
    void evaluate(Candidate& c,const std::vector<Mutation>& mutations, bool append=false) const {
        if (epoch_==std::numeric_limits<std::uint64_t>::max()) throw std::overflow_error("epoch exhausted");
        std::map<std::string,Bag> statement_delta;
        if (!append) {
            for (const auto& d:defs_) c.changes.emplace(d.name,Bag{});
            stage(c,mutations);
            for (const auto& d:defs_) {
                if (d.op=="source") c.stats.source_delta_rows+=c.changes.at(d.name).size();
                else derive(c,d);
            }
        } else {
            c.stats={};
            stage(c,mutations,&statement_delta);
            if(!c.routes_checked)prepare_routes(c);
            if(!c.routes.empty()&&statement_delta.size()==1) {
                const auto& source=*statement_delta.begin();
                c.stats.source_delta_rows=source.second.size();
                for(auto i:c.routes.at(source.first)) {
                    const auto& d=defs_[i];
                    statement_delta[d.name]=derive_statement(c,d,statement_delta);
                }
            } else {
                for (const auto& d:defs_) {
                    if(d.op=="source") c.stats.source_delta_rows+=statement_delta[d.name].size();
                    else statement_delta[d.name]=derive_statement(c,d,statement_delta);
                }
            }
        }
        if (c.validate) for (const auto& name:required_) {
            bool nonempty=false;
            visible(c,name,[&](const Row&,I) { nonempty=true; return false; },&c.stats);
            if (nonempty) throw std::logic_error("required-empty relation is nonempty");
        }
        const auto& changed=append?statement_delta:c.changes;
        // Preserve logical work admission without visiting each effect again.
        if(mode_==Mode::Overlay)for(const auto& item:changed) {
            c.stats.skipped_work+=item.second.size();
            if(c.stats.rows_visited+c.stats.visibility_entries+c.stats.skipped_work>1000000)
                throw std::length_error("maintenance work limit exceeded");
        }
        for(const auto& item:c.changes)c.stats.delta_entries+=item.second.size();
        c.stats.publication_row_effects=c.stats.delta_entries;
        c.stats.retained_candidate_rows=c.stats.delta_entries;
        for (const auto& item:c.visible) c.stats.retained_candidate_rows+=item.second.size();
    }

public:
    static void validate_catalog(const std::vector<Definition>& defs,const std::vector<std::string>& required) {
        if(defs.size()>1024)throw std::length_error("catalog definition limit exceeded");
        const auto widths=refpot::model::Model::bind_widths(defs,required);
        // Check extensions last to preserve the binder's first error.
        for(const auto& d:defs) {
            if(d.right_column&&(d.op!="filter"||*d.right_column>=widths.at(d.name)))
                throw std::invalid_argument("filter column out of bounds");
        }
    }
    explicit Model(std::vector<Definition> defs,std::vector<std::string> required,Mode mode=Mode::Overlay)
      : defs_(std::move(defs)),required_(std::move(required)),mode_(mode) {
        validate_catalog(defs_,required_);
        for (std::size_t i=0;i<defs_.size();++i) {
            index_.emplace(defs_[i].name,i); state_.emplace(defs_[i].name,Bag{});
            row_counts_.push_back(0);
            sources_only_ &= defs_[i].op=="source";
        }
    }
    // Restore a complete accepted image privately without rebuilding derived state.
    Model(std::vector<Definition> defs,std::vector<std::string> required,
          std::map<std::string,Bag> image,Mode mode)
      : Model(std::move(defs),std::move(required),mode) {
        if(image.size()!=defs_.size())throw std::invalid_argument("recovery relation count mismatch");
        std::map<std::string,std::size_t> widths;
        for(const auto& d:defs_) {
            const std::size_t width=d.op=="source"?d.width:d.op=="map"?d.exprs.size():d.op=="group"?3:
                d.op=="join"?widths.at(d.left)+widths.at(d.right):
                d.op=="filter"?widths.at(d.input):widths.at(d.left);
            auto found=image.find(d.name);
            if(found==image.end())throw std::invalid_argument("recovery relation missing");
            __int128 rows=0;
            std::set<I> source_keys;
            for(const auto& entry:found->second) {
                if(entry.second<=0||entry.first.size()!=width)
                    throw std::invalid_argument("invalid recovery tuple or multiplicity");
                rows+=entry.second;
                if(rows>100000)throw std::length_error("recovery relation row limit exceeded");
                if(d.op=="source") {
                    if(entry.second!=1)throw std::invalid_argument("source multiplicity must be one in recovery image");
                    if(!source_keys.insert(entry.first[0]).second)
                        throw std::invalid_argument("duplicate source primary key in recovery image");
                }
            }
            state_.at(d.name).swap(found->second);
            row_counts_.at(index_.at(d.name))=static_cast<I>(rows);
            widths.emplace(d.name,width);
        }
        for(const auto& name:required_)if(!state_.at(name).empty())
            throw std::invalid_argument("recovery image violates required-empty constraint");
    }
    void add_source(const Definition& definition) { add_source(definition,[](const auto&){}); }
    template<class BeforePublish>
    void add_source(const Definition& definition,BeforePublish&& before_publish) {
        if(defs_.size()>=1024)throw std::length_error("catalog definition limit exceeded");
        if (active_) throw std::logic_error("cannot change catalog during transaction");
        if (epoch_==std::numeric_limits<std::uint64_t>::max()) throw std::overflow_error("epoch exhausted");
        if (definition.op!="source" || !definition.width) throw std::invalid_argument("invalid source definition");
        refpot::model::Model check({definition},{});
        if (index_.count(definition.name)) throw std::invalid_argument("duplicate relation");
        auto defs=defs_; auto index=index_;
        defs.push_back(definition); index.emplace(definition.name,defs.size()-1);
        std::map<std::string,Bag> empty; empty.emplace(definition.name,Bag{});
        auto node=empty.extract(definition.name);
        auto counts=row_counts_;counts.push_back(0);
        before_publish(definition);
        pending_probe_=nullptr;defs_.swap(defs); index_.swap(index);
        state_.insert(std::move(node)); row_counts_.swap(counts);
        ++epoch_;
    }
    void add_required_empty(const std::string& name) { add_required_empty(name,[](const auto&){}); }
    template<class BeforePublish>
    void add_required_empty(const std::string& name,BeforePublish&& before_publish) {
        if(active_) throw std::logic_error("cannot change constraints during transaction");
        auto p=index_.find(name); if(p==index_.end()) throw std::invalid_argument("unknown required-empty relation");
        if(!state_.at(name).empty()) throw std::logic_error("required-empty relation is nonempty");
        // Each SQL assertion keeps its own name-to-relation catalog entry, even
        // when another assertion already requires this relation to be empty.
        auto next=required_; next.push_back(name); before_publish(next); required_.swap(next);
    }
    std::unique_ptr<Model> replace_definitions(const std::vector<Definition>& definitions,
                                               const std::set<std::string>& affected) const {
        if (active_) throw std::logic_error("cannot evolve catalog during transaction");
        if (affected.empty()) throw std::invalid_argument("empty evolution set");
        std::vector<Definition> retained, replacements;
        std::vector<std::string> retained_required;
        std::map<std::string,Bag> placeholders;
        retained.reserve(definitions.size()); replacements.reserve(affected.size());
        for (const auto& d : definitions) {
            if (affected.count(d.name)) replacements.push_back(d);
            else {
                retained.push_back(d);
                placeholders.emplace(d.name, Bag{});
            }
        }
        for (const auto& name : required_) if (!affected.count(name)) retained_required.push_back(name);
        auto next = std::make_unique<Model>(std::move(retained), std::move(retained_required), std::move(placeholders), mode_);
        next->source_mutation_applications_=source_mutation_applications_;
        next->materialized_entries_=materialized_entries_;
        next->maintenance_steps_=maintenance_steps_;
        try {
            next->add_definitions(replacements,
                [&](const std::string& name)->const Bag& { return state_.at(name); },
                [](const auto&,const auto&,const auto&){});
        } catch (...) {
            maintenance_steps_=next->maintenance_steps_;
            throw;
        }
        maintenance_steps_=next->maintenance_steps_;
        for (const auto& name : required_) if (!next->state_.at(name).empty())
            throw std::logic_error("required-empty relation is nonempty");
        next->required_=required_;
        return next;
    }
    // Prepare a recompiled physical graph without copying retained tuples. The
    // compiler supplies a dependency-closed one-to-one new-name -> old-name map.
    std::unique_ptr<Model> prepare_reconfigured(
        const std::vector<Definition>& definitions, const std::vector<std::string>& required,
        const std::map<std::string,std::string>& reuse) const {
        if(active_)throw std::logic_error("cannot evolve catalog during transaction");
        Model validated(definitions,required,mode_);
        std::vector<Definition> retained, additions;
        std::set<std::string> used;
        for(const auto& d:definitions) {
            auto found=reuse.find(d.name);
            if(found==reuse.end()) {
                if(d.op=="source")throw std::invalid_argument("new source in physical reconfiguration");
                additions.push_back(d);
            } else {
                if(!state_.count(found->second)||!used.insert(found->second).second)
                    throw std::invalid_argument("invalid retained physical mapping");
                retained.push_back(d);
            }
        }
        if(retained.size()!=reuse.size())throw std::invalid_argument("unknown retained physical definition");
        auto next=std::make_unique<Model>(std::move(retained),std::vector<std::string>{},mode_);
        next->source_mutation_applications_=source_mutation_applications_;
        next->materialized_entries_=materialized_entries_;
        next->maintenance_steps_=maintenance_steps_;
        next->epoch_=epoch_;
        try {
            next->add_definitions(additions,[&](const std::string& name)->const Bag& {
                return state_.at(reuse.at(name));
            },[](const auto&,const auto&,const auto&){});
        } catch(...) { maintenance_steps_=next->maintenance_steps_;throw; }
        maintenance_steps_=next->maintenance_steps_;
        for(const auto& name:required) {
            auto retained_name=reuse.find(name);
            const auto& image=retained_name==reuse.end()?next->bag(name):bag(retained_name->second);
            if(!image.empty())throw std::logic_error("required-empty relation is nonempty");
        }
        next->required_=required;
        return next;
    }
    // Map slots and names are already allocated. Bag swap preserves tuple nodes.
    void publish_reconfigured_from(Model& old,const std::map<std::string,std::string>& reuse) noexcept {
        lookup_.reset();old.lookup_.reset();pending_probe_=old.pending_probe_=nullptr;
        for(const auto& names:reuse) {
            state_.at(names.first).swap(old.state_.at(names.second));
            row_counts_.at(index_.at(names.first))=old.row_counts_.at(old.index_.at(names.second));
        }
    }
    // Transfer untouched bags and counts only after all fallible preparation and durable append.
    void publish_retained_from(Model& old,const std::set<std::string>& affected) noexcept {
        lookup_.reset();old.lookup_.reset();pending_probe_=old.pending_probe_=nullptr;
        for (auto it=defs_.begin();it!=defs_.end();++it) {
            if (affected.count(it->name)) continue;
            auto bag=old.state_.extract(it->name);
            if (!bag.empty()) {
                state_.erase(it->name); state_.insert(std::move(bag));
                row_counts_.at(index_.at(it->name))=old.row_counts_.at(old.index_.at(it->name));
            }
        }
    }
    void add_definitions(const std::vector<Definition>& additions) { add_definitions(additions,[&](const std::string& name)->const Bag& { return state_.at(name); },[](const auto&,const auto&,const auto&){}); }
    template<class BeforePublish>
    void add_definitions(const std::vector<Definition>& additions,BeforePublish&& before_publish) {
        add_definitions(additions,[&](const std::string& name)->const Bag& { return state_.at(name); },std::forward<BeforePublish>(before_publish));
    }
    template<class ParentLookup,class BeforePublish>
    void add_definitions(const std::vector<Definition>& additions,ParentLookup&& parent_lookup,BeforePublish&& before_publish) {
        if(active_) throw std::logic_error("cannot change catalog during transaction");
        if(additions.empty()) return;
        if(defs_.size()+additions.size()>1024) throw std::length_error("catalog definition limit exceeded");
        // Copy metadata only. Existing relation nodes are never copied or replaced.
        auto defs=defs_; auto index=index_;
        for(const auto& d:additions) {
            if(d.op=="source" || d.name.empty() || index.count(d.name)) throw std::invalid_argument("invalid or duplicate derived definition");
            index.emplace(d.name,defs.size());defs.push_back(d);
        }
        validate_catalog(defs,{});
        std::map<std::string,Bag> added;
        auto counts=row_counts_;counts.reserve(defs.size());
        std::size_t visits=0;
        auto tick=[&] { ++maintenance_steps_;if(++visits>1000000)throw std::length_error("maintenance work limit exceeded"); };
        auto parent=[&](const std::string& name)->const Bag& {
            auto it=added.find(name);return it==added.end()?parent_lookup(name):it->second;
        };
        for(const auto& d:additions) {
            Bag out;I rows=0;
            auto add=[&](const Row& r,I n) {
                if(n<0||n>100000-rows)throw std::length_error("derived row limit exceeded");
                rows+=n;detail::change(out,r,n);
            };
            if(d.op=="map"||d.op=="filter") {
                auto pred=relational::BoundPredicate::bind(d.column,d.cmp.empty()?"eq":d.cmp,d.value);
                pred.right_column=d.right_column;
                for(const auto& x:parent(d.input)) {
                    tick();
                    if(d.op=="map") {Row r;for(const auto& e:d.exprs)r.push_back(detail::eval(e,x.first));add(r,x.second);}
                    else if(pred.matches(x.first))add(x.first,x.second);
                }
            } else if(d.op=="union") {
                for(const auto& name:{d.left,d.right})for(const auto& x:parent(name)){tick();add(x.first,x.second);}
            } else if(d.op=="join"||d.op=="anti") {
                for(const auto& left:parent(d.left)) {
                    tick();bool matched=false;
                    for(const auto& right:parent(d.right)) {
                        tick();if(left.first[d.left_key]!=right.first[d.right_key])continue;
                        matched=true;if(d.op=="anti")break;
                        const auto n=detail::checked(static_cast<__int128>(left.second)*right.second);
                        if(n>100000-rows)throw std::length_error("derived row limit exceeded");
                        Row r=left.first;r.insert(r.end(),right.first.begin(),right.first.end());add(r,n);
                    }
                    if(d.op=="anti"&&!matched)add(left.first,left.second);
                }
            } else if(d.op=="group") {
                std::map<I,relational::Aggregate> groups;
                for(const auto& x:parent(d.input)){tick();groups[x.first[d.key]].add(x.first[d.value_column],x.second);}
                for(const auto& x:groups){tick();add({x.first,x.second.value(),x.second.count},1);}
            } else throw std::invalid_argument("unsupported initialization operator");
            added.emplace(d.name,std::move(out));
            counts.push_back(rows);
        }
        // All allocation/validation has finished. Persist while the model is still
        // unchanged; node transfers and swaps below are allocation-free publication.
        before_publish(defs,index,added);
        state_.merge(added);row_counts_.swap(counts);pending_probe_=nullptr;defs_.swap(defs);index_.swap(index);sources_only_=false;++epoch_;
    }
    void prepare(const std::vector<Mutation>& mutations,bool validate=true) {
        if (active_) { rollback(); throw std::logic_error("transaction already active"); }
        auto candidate=std::make_unique<Candidate>(); candidate->validate=validate;
        candidate->row_counts=row_counts_;
        evaluate(*candidate,mutations);
        active_=std::move(candidate);
    }
    void append(const std::vector<Mutation>& mutations,bool validate=true) {
        if (!active_) { prepare(mutations,validate); return; }
        active_->validate=validate;
        // A failed statement invalidates the WHOLE transaction. This contract lets
        // us extend its private candidate in place instead of copying it first.
        try {
            if (!sources_only_) { evaluate(*active_,mutations,true); return; }
            auto& c=*active_;
            stage(c,mutations);
            c.stats.source_delta_rows=0; c.stats.delta_entries=0;
            c.stats.staged_insert_rows=0; c.stats.retained_candidate_rows=0;
            for(const auto& item:c.changes) c.stats.delta_entries+=item.second.size();
            c.stats.source_delta_rows=c.stats.delta_entries;
            c.stats.publication_row_effects=c.stats.delta_entries;
            c.stats.retained_candidate_rows=c.stats.delta_entries;
            for(const auto& item:c.visible) c.stats.retained_candidate_rows+=item.second.size();
        } catch (...) { rollback(); throw; }
    }
    std::map<std::string,Bag> preview() const {
        if (!active_) throw std::logic_error("no active transaction");
        std::map<std::string,Bag> output;
        for (const auto& item:state_) {
            auto& bag=output.emplace(item.first,Bag{}).first->second;
            visible(*active_,item.first,[&](const Row& row,I count) { bag.emplace(row,count); return true; });
        }
        return output;
    }
    // Borrow rows only for the callback lifetime; callbacks must not mutate this model.
    // Ad hoc queries can read the same candidate visibility without exporting all tables.
    template<class F>
    void scan(const std::string& name, bool candidate, F fn) const {
        if (candidate) {
            if (!active_) throw std::logic_error("no active transaction");
            visible(*active_,name,fn);
        } else {
            for (const auto& item:state_.at(name))
                if (!fn(item.first,item.second)) return;
        }
    }
    bool has_prepared() const noexcept { return static_cast<bool>(active_); }
    std::size_t source_count(const std::string& name) const {
        return (active_?active_->row_counts:row_counts_).at(index_.at(name));
    }
    bool has_leading_key(const std::string& name) const {
        const auto& d=defs_.at(index_.at(name));
        if(d.op=="source"||d.op=="group")return true;
        // SQL projects a group to its public columns. Keeping the group key
        // first still guarantees one row per key, even if aggregates are omitted.
        return d.op=="map"&&!d.exprs.empty()&&d.exprs.front().size()==1&&d.exprs.front().front()=="c0"&&
               defs_.at(index_.at(d.input)).op=="group";
    }
    // Requires a leading key; borrow the row only for the callback lifetime.
    template<class F> void scan_key(const std::string& name,I key,F fn) const {
        if(active_) {
            if(const Row* row=source_row(*active_,name,key))fn(*row,1);
        } else {
            const auto& bag=state_.at(name);
            const auto row=bag.lower_bound(Row{key});
            if(row!=bag.end()&&row->first[0]==key)fn(row->first,row->second);
        }
    }
    std::uint64_t active_candidate_entries() const noexcept {
        if (!active_) return 0;
        std::uint64_t n=0;
        for (const auto& x:active_->visible) n+=x.second.size();
        for (const auto& x:active_->changes) n+=x.second.size();
        return n;
    }
    void validate_constraints() const {
        for(const auto& name:required_) {
            bool nonempty=false;
            if(active_) visible(*active_,name,[&](const Row&,I){nonempty=true;return false;});
            else nonempty=!state_.at(name).empty();
            if(nonempty) throw std::logic_error("required-empty relation is nonempty");
        }
    }
    void commit() { commit([](const auto&){}); }
    template<class BeforePublish>
    void commit(BeforePublish&& before_publish) {
        if (!active_) throw std::logic_error("no active transaction");
        validate_constraints();
        if(pending_probe_&&!active_->changes.at(pending_probe_->left).empty())pending_probe_=nullptr;
        // Modular publication can swap a materialized bag even after cancellation.
        if(lookup_&&(!active_->changes.at(lookup_->source).empty()||active_->visible.count(lookup_->source)))lookup_.reset();
        before_publish(active_->changes);
        if (mode_==Mode::Modular) {
            // All map allocation and relation preparation finished in prepare().
            for (auto& item:active_->visible) state_.at(item.first).swap(item.second);
        } else {
            for (auto& item:active_->changes) {
                auto& target=state_.at(item.first);
                for (auto it=item.second.begin();it!=item.second.end();) {
                    auto current=it++;
                    const auto& x=*current;
                    auto old=target.find(x.first);
                    // Checked against this exact base during prepare; no intervening writers.
                    I count=static_cast<I>(static_cast<__int128>(old==target.end()?0:old->second)+x.second);
                    if (!count) { if (old!=target.end()) target.erase(old); }
                    else if (old!=target.end()) old->second=count;
                    else {
                        // For an absent tuple the delta is its final multiplicity.
                        // The callback has consumed the changes; both bags use
                        // the same allocator, so transfer the node without copying.
                        target.insert(item.second.extract(current));
                    }
                }
            }
        }
        row_counts_.swap(active_->row_counts);
        stats_=active_->stats; ++epoch_; active_.reset();
    }
    void rollback() noexcept { active_.reset(); }
    void apply(const std::vector<Mutation>& mutations) { prepare(mutations,true); commit(); }
    std::map<std::string,Bag> snapshot() const { return state_; }
    const Bag& bag(const std::string& name) const { return state_.at(name); }
    Stats stats() const { return stats_; }
    Stats candidate_stats() const {
        if(!active_)throw std::logic_error("no active transaction");
        return active_->stats;
    }
    std::uint64_t maintenance_steps() const noexcept { return maintenance_steps_; }
    std::uint64_t source_mutation_applications() const { return source_mutation_applications_; }
    std::uint64_t materialized_entries() const { return materialized_entries_; }
    std::uint64_t epoch() const { return epoch_; }
    const std::vector<Definition>& definitions() const noexcept { return defs_; }
    const std::vector<std::string>& required_empty() const noexcept { return required_; }
    const std::map<std::string,Bag>& committed_state() const noexcept { return state_; }
    const std::map<std::string,Bag>& prepared_changes() const {
        if(!active_)throw std::logic_error("no active transaction");
        return active_->changes;
    }
};
}
