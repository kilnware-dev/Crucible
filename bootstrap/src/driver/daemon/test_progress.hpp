#pragma once

#include "driver/test_progress_protocol.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iomanip>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace driver::daemon {

// Purely presentational: no progress record can establish a runtime verdict
// or authorize reuse. Only the exact native exit/receipt protocol can do so.
struct TestProgressSnapshot {
    std::string target, current;
    std::size_t completed{}, total{}, passed{}, failed{}, reused{}, blocked{};
    std::chrono::milliseconds elapsed{}, last{};
    bool finished{}, totals_known{};
    std::optional<bool> successful;
};

class TestProgress {
    using Clock = std::chrono::steady_clock;
    using Duration = std::chrono::nanoseconds;
    using Callback = std::function<void(const TestProgressSnapshot&)>;
    struct Stamp { std::int64_t tick{}, frequency{}; };
    struct Harness { std::size_t id{}; std::string name; };
    struct Registration {
        std::string name, leaf;
        std::vector<Harness> parents;
    };
    struct Branch { std::size_t id{}; bool last{}; };

    std::ostream& out;
    Callback changed;
    TestProgressSnapshot state;
    const bool interactive;
    const std::optional<std::vector<std::string>> expected;
    const std::string mask;
    const Clock::time_point launched = Clock::now();
    std::vector<Registration> registrations;
    std::vector<Branch> branches;
    std::string pending, suppress;
    std::size_t index{}, planned_reuse{};
    std::optional<Stamp> started, suite_started, suite_finished;
    bool began{}, running{}, suite_open{}, suite_closed{}, invalid{}, snapshot_dirty{};

    static std::optional<std::string> unhex(std::string_view input) {
        if (input.empty() || (input.size() & 1)) return {};
        const auto digit=[](char c)->int {
            if (c >= '0' && c <= '9') return c-'0';
            if (c >= 'a' && c <= 'f') return c-'a'+10;
            return -1;
        };
        std::string result;
        for (std::size_t i=0;i<input.size();i+=2) {
            const auto a=digit(input[i]), b=digit(input[i+1]);
            if (a<0 || b<0) return {};
            const char c=static_cast<char>((a<<4)|b);
            if (c=='\n' || c=='\r' || c=='\0') return {};
            result+=c;
        }
        return result;
    }
    template<class T>
    static bool integer(std::string_view value,T& result) {
        const auto parsed=std::from_chars(value.data(),value.data()+value.size(),result);
        return parsed.ec==std::errc{} && parsed.ptr==value.data()+value.size();
    }
    static std::optional<Duration> between(std::optional<Stamp> a, std::optional<Stamp> b) {
        if (!a || !b || a->frequency<=0 || a->frequency!=b->frequency || a->tick<0 || b->tick<a->tick) return {};
        const auto seconds = static_cast<long double>(b->tick-a->tick) / a->frequency;
        if (seconds > static_cast<long double>(Duration::max().count()) / 1000000000) return {};
        return Duration(static_cast<Duration::rep>(seconds*1000000000));
    }
    static std::string time_text(std::optional<Duration> duration) {
        if (!duration) return "time unavailable";
        std::ostringstream result;
        if (duration->count() < 1000) result << duration->count() << " ns";
        else if (duration->count() < 1000000) result << std::fixed << std::setprecision(1) << duration->count()/1000.0 << " us";
        else if (duration->count() < 1000000000) result << std::fixed << std::setprecision(2) << duration->count()/1000000.0 << " ms";
        else result << std::fixed << std::setprecision(2) << duration->count()/1000000000.0 << " s";
        return result.str();
    }
    static std::optional<Stamp> stamp(std::istringstream& record, bool& ok,
            std::optional<Stamp>* body_start = nullptr) {
        std::string first, second, third, extra;
        Stamp time; int status{};
        ok=static_cast<bool>(record>>first>>second>>third) &&
            integer(first,time.tick) && integer(second,time.frequency) && integer(third,status);
        if (!ok) return {};
        if (record>>extra) {
            // Compact progress records carry the body-start stamp on E.
            // Its frequency is the same native suite clock. Legacy records
            // may still supply a start stamp separately in S.
            Stamp start{0,time.frequency};
            std::string start_status;
            int valid{};
            ok=body_start && static_cast<bool>(record>>start_status) &&
                integer(extra,start.tick) && integer(start_status,valid) && !(record>>extra);
            if (!ok) return {};
            *body_start = valid==1 && start.frequency>0 && start.tick>=0 ? std::optional<Stamp>(start) : std::nullopt;
        }
        if (status!=1 || time.frequency<=0 || time.tick<0) return {};
        return time;
    }
    std::string indent() const {
        std::string result;
        for (const auto& branch : branches) result += branch.last ? "    " : "│   ";
        return result;
    }
    bool shares(std::size_t i, std::size_t j,std::size_t depth) const {
        if (i>=registrations.size() || j>=registrations.size()) return false;
        const auto& a=registrations[i].parents;
        const auto& b=registrations[j].parents;
        if (a.size()<depth || b.size()<depth) return false;
        for (std::size_t k=0;k<depth;++k) if (a[k].id!=b[k].id) return false;
        return true;
    }
    // Only the registration's actual class identities establish structure.
    // User-selected names, including names with "::", are merely display text.
    void open_parents(std::size_t i,std::size_t depth) {
        const auto& parents=registrations[i].parents;
        std::size_t common{};
        while (common<branches.size() && common<depth && branches[common].id==parents[common].id) ++common;
        branches.resize(common);
        for (;common<depth;++common) {
            std::size_t next=i+1;
            while (shares(i,next,common+1)) ++next;
            const bool last=!shares(i,next,common);
            out << indent() << (last ? "└── " : "├── ") << parents[common].name << '\n';
            branches.push_back({parents[common].id,last});
        }
    }
    void leaf(std::size_t i,std::string_view result,std::optional<Duration> elapsed={},bool timed=false) {
        const auto& test=registrations[i];
        open_parents(i,test.parents.size());
        std::string display(result);
        // Keep qualified legacy names in plain output for copy/paste and
        // scripts. The full-screen tree has its own hierarchy already.
        if (interactive) {
            const auto space=display.find(' ');
            if (space!=std::string::npos && std::string_view(display).substr(space+1).starts_with(test.name))
                display.replace(space+1,test.name.size(),test.leaf);
        }
        // Selective runs contain only standalone tests. Reused leaves are
        // appended after their exact receipt is verified, so retain the
        // continuation until those final leaves have been printed.
        const bool more=shares(i,i+1,test.parents.size()) || mask.find('0')!=std::string::npos;
        out << indent() << (more ? "├── " : "└── ") << display;
        if (timed) out << " (" << time_text(elapsed) << ')';
        out << '\n';
    }
    void publish() { snapshot_dirty=true; }
    void deliver() {
        if (!snapshot_dirty) return;
        snapshot_dirty=false;
        state.elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-launched);
        if (changed) changed(state);
    }
    void reject() {
        if (invalid) return;
        invalid=true;
        state.totals_known=false;
        state.current="Progress records incomplete";
        out << "[test] Runner progress records unavailable or out of sequence; verdict is independent\n" << std::flush;
        publish();
    }
    bool record(std::string_view body) {
        if (invalid) return false;
        std::istringstream line{std::string(body)};
        char type{};
        std::string arg, extra;
        if (!(line>>type)) return false;
        if (type=='B') {
            std::size_t total{};
            if (began || !(line>>arg) || !integer(arg,total) || (line>>extra) || total>1000000 ||
                (expected && total!=expected->size()) || (!mask.empty() && total!=mask.size())) return false;
            began=true;
            state.total=total;
            state.totals_known=true;
            state.current="Preparing test suite";
            out << "[test] " << total << " registered tests";
            if (!mask.empty()) out << " (" << std::count(mask.begin(),mask.end(),'1') << " selected, "
                << std::count(mask.begin(),mask.end(),'0') << " reuse candidates)";
            out << '\n'; publish();
            return true;
        }
        if (!began) return false;
        if (type=='R') {
            std::size_t i{}; std::string full, leaf;
            if (!(line>>arg>>full>>leaf) || !integer(arg,i) || i!=registrations.size() || i>=state.total || suite_open) return false;
            auto name=full=="-" ? std::optional<std::string>{} : unhex(full);
            auto short_name=unhex(leaf);
            if ((full!="-" && !name) || !short_name) return false;
            Registration test{{},std::move(*short_name),{}};
            while (line>>arg) {
                const auto colon=arg.find(':'); std::size_t id{};
                if (colon==std::string::npos || !integer(std::string_view(arg).substr(0,colon),id)) return false;
                auto label=unhex(std::string_view(arg).substr(colon+1));
                if (!label || test.parents.size()>256) return false;
                test.parents.push_back({id,std::move(*label)});
            }
            std::string qualified;
            for (const auto& parent : test.parents) qualified+=parent.name+"::";
            qualified+=test.leaf;
            if ((name && *name!=qualified) || (expected && (*expected)[i]!=qualified)) return false;
            test.name=std::move(qualified);
            registrations.push_back(std::move(test));
            return true;
        }
        if (registrations.size()!=state.total) return false;
        if (type=='T') {
            if (suite_open) return false;
            bool ok{}; suite_started=stamp(line,ok);
            if (!ok) return false;
            suite_open=true; state.current="Running tests"; publish();
            return true;
        }
        if (!suite_open || suite_closed) return false;
        if (type=='Z') {
            if (running || index!=state.total) return false;
            bool ok{}; suite_finished=stamp(line,ok);
            if (!ok) return false;
            suite_closed=true; state.current="Finishing test process"; publish();
            return true;
        }
        std::size_t i{};
        if (!(line>>arg) || !integer(arg,i) || i>=state.total) return false;
        if (type=='H' || type=='D' || type=='A') {
            std::size_t depth{};
            if (running || !(line>>arg) || !integer(arg,depth) || depth>=registrations[i].parents.size()) return false;
            if (type=='A') {
                std::string encoded;
                if (!(line>>encoded) || (line>>extra)) return false;
                auto message=unhex(encoded);
                if (!message || !message->starts_with("FAIL ")) return false;
                open_parents(i,depth+1);
                out << indent() << *message << '\n';
                suppress=std::move(*message);
                publish(); return true;
            }
            if (line>>extra) return false;
            if (type=='H') {
                if (i!=index) return false;
                open_parents(i,depth+1);
            }
            state.current=registrations[i].parents[depth].name + (type=='H' ? " setup" : " teardown");
            publish(); return true;
        }
        if (i!=index) return false;
        auto& test=registrations[i];
        if (type=='S') {
            if (running || (!mask.empty() && mask[i]!='1')) return false;
            // Start notification can be untimed: the native runner takes
            // the actual start after flushing it, then sends it on E.
            line>>std::ws;
            started.reset();
            if (!line.eof()) {
                bool ok{}; started=stamp(line,ok);
                if (!ok) return false;
            }
            open_parents(i,test.parents.size());
            running=true;
            state.current=test.name;
            if (!interactive) out << "[test] " << i+1 << '/' << state.total << " RUN " << test.name
                << " (" << state.total-i-1 << " remaining after this test)\n";
            publish(); return true;
        }
        if (type=='E') {
            std::string status, encoded;
            if (!running || !(line>>status>>encoded) || (status!="P" && status!="F")) return false;
            const auto prefix=(status=="P" ? "PASS " : "FAIL ")+test.name;
            auto result=encoded=="-" && status=="P" ? std::optional<std::string>(prefix) : unhex(encoded);
            if (!result || !result->starts_with(prefix)) return false;
            bool ok{}; const auto ended=stamp(line,ok,&started);
            if (!ok) return false;
            const auto elapsed=between(started,ended);
            if (elapsed) state.last=std::chrono::duration_cast<std::chrono::milliseconds>(*elapsed);
            else state.last={};
            if (status=="P") ++state.passed; else ++state.failed;
            running=false;
            suppress=*result;
            leaf(i,*result,elapsed,true);
        } else if (type=='X') {
            if (running || !mask.empty() || (line>>extra)) return false;
            ++state.blocked;
            suppress="BLOCKED "+test.name;
            leaf(i,suppress);
        } else if (type=='K') {
            if (running || mask.empty() || mask[i]!='0' || (line>>extra)) return false;
            ++planned_reuse;
        } else return false;
        ++index; state.completed=index;
        state.current="Running tests";
        publish();
        return true;
    }
    void forward(std::string_view text) {
        if (!text.empty()) out.write(text.data(),static_cast<std::streamsize>(text.size()));
    }
public:
    TestProgress(std::ostream& output,std::string target,bool full_screen,Callback callback={},
        std::optional<std::vector<std::string>> names={},std::string selection={})
        : out(output),changed(std::move(callback)),interactive(full_screen),expected(std::move(names)),mask(std::move(selection)) {
        state.target=std::move(target); state.current="Starting test process";
        if (expected) { state.total=expected->size(); state.totals_known=true; }
        publish();
        deliver();
    }
    // Collect only framed records and their exact generated legacy result
    // line, preserving every other output byte including partial lines.
    void write(std::string_view bytes) {
        pending.append(bytes);
        for (;;) {
            if (!suppress.empty()) {
                const auto length=suppress.size();
                if (pending.size() <= length && std::string_view(suppress).starts_with(pending)) break;
                if (pending.starts_with(suppress)) {
                    if (pending.size()==length+1 && pending.back()=='\r') break;
                    if (pending.size()>length && pending[length]=='\n') pending.erase(0,length+1);
                    else if (pending.size()>length+1 && pending[length]=='\r' && pending[length+1]=='\n') pending.erase(0,length+2);
                }
                suppress.clear();
            }
            constexpr std::string_view marker=test_progress_prefix;
            const auto start=pending.find(marker);
            if (start==std::string::npos) {
                std::size_t tail=std::min(pending.size(),marker.size()-1);
                while (tail && !marker.starts_with(std::string_view(pending).substr(pending.size()-tail))) --tail;
                forward(std::string_view(pending).substr(0,pending.size()-tail));
                pending.erase(0,pending.size()-tail);
                break;
            }
            forward(std::string_view(pending).substr(0,start)); pending.erase(0,start);
            const auto newline=pending.find('\n');
            if (newline==std::string::npos) {
                if (pending.size()>65536) { reject(); pending.clear(); }
                break;
            }
            auto body=std::string_view(pending).substr(marker.size(),newline-marker.size());
            if (!body.empty() && body.back()=='\r') body.remove_suffix(1);
            if (!record(body)) reject();
            pending.erase(0,newline+1);
        }
        out << std::flush;
        deliver();
    }
    void finish(bool passed,bool sealed=false,const std::vector<std::string>& verified_reuse={}) {
        forward(pending); pending.clear(); suppress.clear();
        if (!began) {
            state.totals_known=false;
            state.current=passed ? "Tests passed; progress unavailable" : "Tests failed; progress unavailable";
        } else if (!suite_closed) {
            state.current=running ? "Interrupted: "+state.current : "Execution ended before all tests completed";
            out << "[test] Progress incomplete: " << state.completed << '/' << state.total << " tests accounted for\n";
        } else state.current=passed ? "Tests passed" : "Tests failed";
        state.finished=true;
        state.successful=passed;
        // These names come from the sealed resident cache plan, not from
        // advisory K records. No REUSED line is emitted before completion.
        state.reused=sealed ? verified_reuse.size() : 0;
        if (sealed) {
            for (std::size_t i=0;i<verified_reuse.size();++i)
                out << (i+1==verified_reuse.size() ? "└── " : "├── ") << "REUSED " << verified_reuse[i] << '\n';
        } else state.completed-=planned_reuse;
        if (state.totals_known) {
            out << "[test] " << state.passed << " passed, " << state.failed << " failed, "
                << state.blocked << " blocked, " << state.reused << " reused, "
                << (state.total-state.completed) << " remaining";
        } else out << "[test] Counts unavailable";
        const auto native_duration=between(suite_started,suite_finished);
        if (native_duration) out << " | suite " << time_text(native_duration);
        out << " | total " << time_text(std::chrono::duration_cast<Duration>(Clock::now()-launched)) << '\n' << std::flush;
        publish();
        deliver();
    }
};

} // namespace driver::daemon
