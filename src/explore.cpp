#include "ironwood/sim/explore.hpp"

#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "instances.hpp"
#include "ironwood/check/linearizability.hpp"
#include "ironwood/plant.hpp"
#include "ironwood/sim/strategies.hpp"

namespace iw::sim {
namespace {

using namespace detail;
using check::op;
using check::op_type;
using ebr_s = ebr_domain<sp>;
using hp_s = hp_domain<sp>;
using none_s = immediate_domain<sp>;

std::string num(std::int64_t v) { return std::to_string(v); }
op mk(op_type t, std::int64_t a = 0, std::int64_t b = 0);

template <class D>
class queue_inst : public instance {
 public:
  queue_inst() : d_(make_domain<D>()), q_(*d_) {}
  void apply(op& o) override {
    note_slot(o.thread);
    if (o.type == op_type::enq) {
      q_.enqueue(o.arg);
      o.ok = true;
    } else {
      auto r = q_.dequeue();
      o.ok = r.has_value();
      o.value = r.value_or(0);
    }
  }
  std::string dump(labeler& l) override {
    using node = typename ms_queue<std::int64_t, D>::node;
    l.name(&q_.head_link(), "head");
    l.name(&q_.tail_link(), "tail");
    const node* h = q_.head_peek();
    std::string nodes = chain_json(
        h, [](const node* n) { return iw::detail::peek(n->next) ? reinterpret_cast<std::uintptr_t>(iw::detail::peek(n->next)) : 0; },
        [&](const node* n, std::uint64_t w) {
          l.name(&n->next, l.node(n) + ".next");
          return node_json(l, n, n == h ? "dummy" : num(n->value), w, n == h);
        });
    return "{\"kind\":\"list\",\"roots\":[{\"name\":\"head\",\"to\":" + quote(l.node(h)) +
           "},{\"name\":\"tail\",\"to\":" + quote(l.node(q_.tail_peek())) + "}],\"nodes\":" + nodes +
           ",\"reclaim\":" + reclaim_json(*d_, *this, l) + "}";
  }
  std::size_t double_frees() const override { return d_->double_frees(); }

 private:
  std::unique_ptr<D> d_;
  ms_queue<std::int64_t, D> q_;
};

template <class D>
class stack_inst : public instance {
 public:
  stack_inst() : d_(make_domain<D>()), s_(*d_) {}
  void apply(op& o) override {
    note_slot(o.thread);
    if (o.type == op_type::push) {
      s_.push(o.arg);
      o.ok = true;
    } else {
      auto r = s_.pop();
      o.ok = r.has_value();
      o.value = r.value_or(0);
    }
  }
  std::string dump(labeler& l) override {
    using node = typename treiber_stack<std::int64_t, D>::node;
    l.name(&s_.top_link(), "top");
    const node* t = s_.top_peek();
    std::string nodes = chain_json(
        t, [](const node* n) { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(iw::detail::peek(n->next))); },
        [&](const node* n, std::uint64_t w) {
          l.name(&n->next, l.node(n) + ".next");
          return node_json(l, n, num(n->value), w, false);
        });
    return "{\"kind\":\"list\",\"roots\":[{\"name\":\"top\",\"to\":" + quote(l.node(t)) + "}],\"nodes\":" + nodes +
           ",\"reclaim\":" + reclaim_json(*d_, *this, l) + "}";
  }
  std::size_t double_frees() const override { return d_->double_frees(); }

 private:
  std::unique_ptr<D> d_;
  treiber_stack<std::int64_t, D> s_;
};

template <class D>
class set_inst : public instance {
 public:
  set_inst() : d_(make_domain<D>()), s_(*d_) {}
  void apply(op& o) override {
    note_slot(o.thread);
    if (o.type == op_type::insert) o.ok = s_.insert(o.arg);
    else if (o.type == op_type::remove) o.ok = s_.remove(o.arg);
    else o.ok = s_.contains(o.arg);
  }
  std::string dump(labeler& l) override {
    using node = typename harris_set<D>::node;
    l.name(&s_.head_link(), "head");
    std::uint64_t hw = iw::detail::peek(s_.head_link());
    const node* first = reinterpret_cast<const node*>(static_cast<std::uintptr_t>(hw & ~std::uint64_t{1}));
    std::string nodes = chain_json(
        first, [](const node* n) { return static_cast<std::uint64_t>(iw::detail::peek(n->next)); },
        [&](const node* n, std::uint64_t w) {
          l.name(&n->next, l.node(n) + ".next");
          return node_json(l, n, num(n->value), w, false);
        });
    return "{\"kind\":\"list\",\"roots\":[{\"name\":\"head\",\"to\":" + quote(l.node(first)) + "}],\"nodes\":" +
           nodes + ",\"reclaim\":" + reclaim_json(*d_, *this, l) + "}";
  }
  std::size_t double_frees() const override { return d_->double_frees(); }

 private:
  std::unique_ptr<D> d_;
  harris_set<D> s_;
};

template <class D>
class map_inst : public instance {
 public:
  map_inst() : d_(make_domain<D>()), m_(*d_, 1, 1) {}
  void apply(op& o) override {
    note_slot(o.thread);
    auto k = static_cast<std::uint64_t>(o.arg);
    if (o.type == op_type::put) {
      o.ok = m_.put(k, o.arg2);
    } else if (o.type == op_type::erase) {
      o.ok = m_.erase(k);
    } else {
      auto r = m_.get(k);
      o.ok = r.has_value();
      o.value = r.value_or(0);
    }
  }
  std::string dump(labeler& l) override {
    using node = typename so_map<std::int64_t, D>::node;
    l.name(&m_.head_link(), "head");
    const node* first = reinterpret_cast<const node*>(static_cast<std::uintptr_t>(iw::detail::peek(m_.head_link())));
    std::string nodes = chain_json(
        first, [](const node* n) { return static_cast<std::uint64_t>(iw::detail::peek(n->next)); },
        [&](const node* n, std::uint64_t w) {
          l.name(&n->next, l.node(n) + ".next");
          std::string text = n->dummy ? "bucket " + num(static_cast<std::int64_t>(so_map<std::int64_t, D>::reverse(n->okey)))
                                      : num(static_cast<std::int64_t>(n->key)) + ":" + num(n->value);
          return node_json(l, n, text, w, n->dummy);
        });
    return "{\"kind\":\"list\",\"roots\":[{\"name\":\"head\",\"to\":" + quote(l.node(first)) +
           "}],\"buckets\":" + std::to_string(m_.bucket_count()) + ",\"nodes\":" + nodes +
           ",\"reclaim\":" + reclaim_json(*d_, *this, l) + "}";
  }
  std::size_t double_frees() const override { return d_->double_frees(); }

 private:
  std::unique_ptr<D> d_;
  so_map<std::int64_t, D> m_;
};

class ring_inst : public instance {
 public:
  ring_inst() : r_(2) {}
  void apply(op& o) override {
    note_slot(o.thread);
    if (o.type == op_type::enq) {
      o.ok = r_.try_push(o.arg);
    } else {
      auto v = r_.try_pop();
      o.ok = v.has_value();
      o.value = v.value_or(0);
    }
  }
  std::string dump(labeler& l) override {
    std::string cells = "[";
    l.name(&r_.enq_counter(), "enq");
    l.name(&r_.deq_counter(), "deq");
    for (std::uint64_t i = 0; i < r_.capacity(); ++i) {
      const auto& c = r_.cell_at(i);
      l.name(&c.seq, "cell" + std::to_string(i) + ".seq");
      if (i) cells += ",";
      cells += "{\"seq\":" + std::to_string(iw::detail::peek(c.seq)) + ",\"value\":" + num(c.value) + "}";
    }
    return "{\"kind\":\"ring\",\"cells\":" + cells + "],\"enq\":" + std::to_string(r_.enq_peek()) +
           ",\"deq\":" + std::to_string(r_.deq_peek()) + "}";
  }
  // After the threads finish the queue must still behave: drain it, then it must accept exactly
  // `capacity` pushes and give them back in order.
  std::string quiescent(const std::function<void(op&)>& exec) override {
    auto run = [&](op_type t, std::int64_t a) {
      op o = mk(t, a);
      o.thread = -1;  // not a scenario thread
      exec(o);
      return o;
    };
    while (run(op_type::deq, 0).ok) {
    }
    auto cap = static_cast<std::int64_t>(r_.capacity());
    for (std::int64_t i = 0; i < cap; ++i)
      if (!run(op_type::enq, 100 + i).ok)
        return "after draining, push " + num(i + 1) + " of " + num(cap) + " into an empty queue failed";
    if (run(op_type::enq, 999).ok) return "a full queue accepted one more element";
    for (std::int64_t i = 0; i < cap; ++i) {
      op v = run(op_type::deq, 0);
      if (!v.ok || v.value != 100 + i) return "after draining, the queue did not return its elements in order";
    }
    return {};
  }
  std::size_t double_frees() const override { return 0; }

 private:
  ring_queue<std::int64_t, sp> r_;
};

struct scenario {
  scenario_info info;
  check::model model;
  std::vector<std::vector<op>> scripts;
  std::function<std::unique_ptr<instance>()> make;
  std::vector<op> init{};  // applied single-threaded before the threads start
};

op mk(op_type t, std::int64_t a, std::int64_t b) {
  op o;
  o.type = t;
  o.arg = a;
  o.arg2 = b;
  return o;
}

std::vector<scenario> build() {
  using M = check::model_kind;
  std::vector<scenario> v;
  auto queue_scripts = std::vector<std::vector<op>>{{mk(op_type::enq, 1), mk(op_type::deq)},
                                                    {mk(op_type::enq, 2), mk(op_type::deq)}};
  v.push_back({{"msq-ebr", "ms_queue", "ebr", "msq-no-help",
                "Two threads each enqueue then dequeue on a Michael-Scott queue with epochs.", 2},
               {M::queue},
               queue_scripts,
               [] { return std::make_unique<queue_inst<ebr_s>>(); }});
  v.push_back({{"msq-hp", "ms_queue", "hp", "",
                "The same queue scenario with hazard pointers (two slots: head and head->next).", 2},
               {M::queue},
               queue_scripts,
               [] { return std::make_unique<queue_inst<hp_s>>(); }});
  v.push_back({{"msq-3", "ms_queue", "ebr", "",
                "Three threads: two enqueuers and a dequeuer (best explored with PCT).", 3},
               {M::queue},
               {{mk(op_type::enq, 1), mk(op_type::enq, 3)}, {mk(op_type::enq, 2)}, {mk(op_type::deq), mk(op_type::deq)}},
               [] { return std::make_unique<queue_inst<ebr_s>>(); }});
  v.push_back({{"treiber-ebr", "treiber_stack", "ebr", "treiber-aba",
                "Stack 10, 20, 30. One thread pops twice while the other pops twice and pushes 9: "
                "the ABA pattern. The planted bug turns deferred reclamation off.", 2},
               {M::stack},
               {{mk(op_type::pop), mk(op_type::pop)}, {mk(op_type::pop), mk(op_type::pop), mk(op_type::push, 9)}},
               [] {
                 if (planted(plant::treiber_aba)) return std::unique_ptr<instance>(std::make_unique<stack_inst<none_s>>());
                 return std::unique_ptr<instance>(std::make_unique<stack_inst<ebr_s>>());
               },
               {mk(op_type::push, 30), mk(op_type::push, 20), mk(op_type::push, 10)}});
  v.push_back({{"treiber-hp", "treiber_stack", "hp", "hp-no-validate",
                "Stack 10, 20, 30 with hazard pointers: one pop races two pops that retire and scan.", 2},
               {M::stack},
               {{mk(op_type::pop)}, {mk(op_type::pop), mk(op_type::pop)}},
               [] { return std::make_unique<stack_inst<hp_s>>(); },
               {mk(op_type::push, 30), mk(op_type::push, 20), mk(op_type::push, 10)}});
  v.push_back({{"set-ebr", "harris_set", "ebr", "list-no-mark",
                "Set {1, 3}. Remove 3 races insert 4 right after it; then both look for 4.", 2},
               {M::set},
               {{mk(op_type::remove, 3), mk(op_type::contains, 4)}, {mk(op_type::insert, 4), mk(op_type::remove, 1)}},
               [] { return std::make_unique<set_inst<ebr_s>>(); },
               {mk(op_type::insert, 1), mk(op_type::insert, 3)}});
  v.push_back({{"set-hp", "harris_set", "hp", "",
                "The set scenario with hazard pointers (three slots: prev, cur, next).", 2},
               {M::set},
               {{mk(op_type::remove, 3), mk(op_type::contains, 4)}, {mk(op_type::insert, 4), mk(op_type::remove, 1)}},
               [] { return std::make_unique<set_inst<hp_s>>(); },
               {mk(op_type::insert, 1), mk(op_type::insert, 3)}});
  v.push_back({{"map-ebr", "so_map", "ebr", "",
                "Split-ordered map starting with one bucket and load factor 1, so puts split buckets.", 2},
               {M::map},
               {{mk(op_type::put, 1, 10), mk(op_type::get, 2), mk(op_type::erase, 1)},
                {mk(op_type::put, 2, 20), mk(op_type::put, 3, 30), mk(op_type::get, 1)}},
               [] { return std::make_unique<map_inst<ebr_s>>(); }});
  v.push_back({{"map-hp", "so_map", "hp", "", "The map scenario with hazard pointers.", 2},
               {M::map},
               {{mk(op_type::put, 1, 10), mk(op_type::get, 2), mk(op_type::erase, 1)},
                {mk(op_type::put, 2, 20), mk(op_type::put, 3, 30), mk(op_type::get, 1)}},
               [] { return std::make_unique<map_inst<hp_s>>(); }});
  v.push_back({{"ring", "ring_queue", "none", "ring-seq-off-by-one",
                "Vyukov ring of capacity 2: a producer and a consumer that wrap around the ring. "
                "Failed try_push/try_pop are allowed; the queue is drained and refilled afterwards.", 2},
               {M::bounded_queue, 2, true},
               {{mk(op_type::enq, 1), mk(op_type::enq, 2), mk(op_type::deq)},
                {mk(op_type::deq), mk(op_type::enq, 3), mk(op_type::deq)}},
               [] { return std::make_unique<ring_inst>(); }});
  v.push_back({{"ring-strict", "ring_queue", "none", "",
                "Vyukov ring checked against a strict bounded queue. Expected to fail: a pop can "
                "report empty right after its own push completed, while that element waits behind a "
                "slower producer's cell.", 2, true},
               {M::bounded_queue, 2, false},
               {{mk(op_type::enq, 1)}, {mk(op_type::enq, 2), mk(op_type::deq)}},
               [] { return std::make_unique<ring_inst>(); }});
  return v;
}

const std::vector<scenario>& table() {
  static const std::vector<scenario> t = build();
  return t;
}

struct outcome {
  std::optional<failure> f;
  std::vector<op> history;  // flattened, thread by thread
  std::vector<std::size_t> witness;
  std::vector<int> picks;
  std::size_t steps = 0;
};

// One execution under strategy s. With rec set, the trace JSON pieces are recorded too.
outcome run_once(const scenario& sc, strategy& s, std::string* rec) {
  std::unique_ptr<instance> inst = sc.make();
  // Setup operations run before the threads exist (no scheduler, so no scheduling points) and
  // enter the history first, as completed operations of thread -1 at times 1, 2, ...
  std::vector<op> setup = sc.init;
  for (std::size_t i = 0; i < setup.size(); ++i) {
    setup[i].thread = -1;
    inst->apply(setup[i]);
    setup[i].call = 2 * i + 1;
    setup[i].ret = 2 * i + 2;
  }
  const std::uint64_t offset = 2 * setup.size();
  std::vector<std::vector<op>> hist = sc.scripts;
  scheduler sched;
  labeler lab;
  std::vector<std::string> states;
  scheduler::options so;
  auto snapshot = [&] {
    std::string d = inst->dump(lab);
    d.pop_back();
    return d + ",\"freed\":" + lab.freed_json() + "}";
  };
  if (rec) {
    states.push_back(snapshot());
    so.on_step = [&] { states.push_back(snapshot()); };
  }
  auto body = [&](int t) {
    auto& mine = hist[static_cast<std::size_t>(t)];
    for (std::size_t i = 0; i < mine.size(); ++i) {
      op o = mine[i];
      o.thread = t;
      o.call = sched.mark(event::type::call, i);
      mine[i].thread = t;
      mine[i].call = o.call;  // kept if the operation is cut short
      inst->apply(o);
      o.ret = sched.mark(event::type::ret, i);
      mine[i] = o;
    }
  };
  outcome out;
  out.f = sched.run(sc.info.threads, body, s, so);
  out.picks = sched.picks();
  for (auto& e : sched.trace())
    if (e.t == event::type::atomic) ++out.steps;
  out.history = setup;
  for (auto& th : hist)
    for (auto& o : th) {
      op shifted = o;
      shifted.call += offset;
      shifted.ret += offset;
      out.history.push_back(shifted);
    }
  if (!out.f) {
    if (inst->double_frees()) out.f = failure{"double-free", "a node was freed twice", -1, 0};
  }
  if (!out.f) {
    check::result r = check::check(out.history, sc.model);
    if (!r.linearizable) {
      out.witness = check::shrink(out.history, sc.model);
      std::string w;
      for (auto i : out.witness) w += (w.empty() ? "" : ", ") + check::describe(out.history[i]);
      out.f = failure{"linearizability",
                      std::string("no order of the operations is a legal ") + check::model_name(sc.model.kind) +
                          " history; minimal witness: " + w,
                      -1, 0};
    }
  }
  // The quiescent check. When a trace is recorded it runs as one more simulated thread, so
  // its operations and atomic steps (for the ring, the push that fails) appear in the trace.
  std::vector<op> check_ops;
  std::vector<event> check_events;
  std::vector<std::string> check_states;
  if (!out.f) {
    std::string q;
    if (rec) {
      scheduler cs;
      replay_strategy in_order({});
      scheduler::options co;
      co.max_steps = 100000;
      co.on_step = [&] { check_states.push_back(snapshot()); };
      cs.run(1, [&](int) {
        q = inst->quiescent([&](op& o) {
          std::size_t i = check_ops.size();
          check_ops.push_back(o);
          o.call = cs.mark(event::type::call, i);
          inst->apply(o);
          o.ret = cs.mark(event::type::ret, i);
          check_ops[i] = o;
        });
      }, in_order, co);
      check_events = cs.trace();
    } else {
      q = inst->quiescent([&](op& o) { inst->apply(o); });
    }
    if (!q.empty()) out.f = failure{"quiescent", q, -1, 0};
  }
  // Clock values of the check continue after the scenario's last event, on lane `threads`.
  const int check_lane = sc.info.threads;
  const std::uint64_t check_base = sched.trace().empty() ? 0 : sched.trace().back().clock;
  if (out.f && out.f->kind == "quiescent" && !check_events.empty()) {
    out.f->thread = check_lane;
    out.f->clock = check_base + check_events.back().clock;
  }
  if (rec) {
    static const char* kinds[] = {"load", "store", "exchange", "cas", "fetch_add", "fetch_sub", "fetch_or", "fence"};
    auto order = [](std::memory_order o) {
      switch (o) {
        case std::memory_order_relaxed: return "relaxed";
        case std::memory_order_acquire: return "acquire";
        case std::memory_order_release: return "release";
        case std::memory_order_acq_rel: return "acq_rel";
        case std::memory_order_seq_cst: return "seq_cst";
        default: return "consume";
      }
    };
    std::string& j = *rec;
    j = "{\"scenario\":" + quote(sc.info.name) + ",\"structure\":" + quote(sc.info.structure) +
        ",\"reclaim\":" + quote(sc.info.reclaim) + ",\"description\":" + quote(sc.info.description) +
        ",\"plant\":" + quote([&] {
#ifdef IRONWOOD_PLANTS
          for (unsigned b = 1; b <= 16; b <<= 1)
            if (active_plants() & b) return std::string(plant_name(static_cast<plant>(b)));
#endif
          return std::string("none");
        }()) +
        ",\"threads\":" + std::to_string(sc.info.threads) +
        (check_ops.empty() ? std::string() : ",\"checkLane\":" + std::to_string(check_lane)) +
        ",\"initial\":" + states[0] + ",\"events\":[";
    bool first = true;
    // Writes the events of one scheduler run; ops[t] are the operations of lane t, st[k - 1]
    // the state after the k-th atomic event.
    auto emit = [&](const std::vector<event>& evs, std::uint64_t cut, int lane, std::uint64_t base,
                    const std::vector<std::string>& st, auto op_of) {
      std::size_t k = 0;
      for (auto& e : evs) {
        if (e.clock > cut) break;
        if (!first) j += ",";
        first = false;
        int th = lane >= 0 ? lane : e.thread;
        std::string clock = std::to_string(base + e.clock);
        if (e.t != event::type::atomic) {
          const op& o = op_of(e);
          bool call = e.t == event::type::call;
          j += "{\"type\":\"" + std::string(call ? "call" : "ret") + "\",\"thread\":" + std::to_string(th) +
               ",\"op\":" + std::to_string(e.op) + ",\"clock\":" + clock +
               ",\"text\":" + quote(call ? check::describe_call(o) : check::describe(o)) + "}";
          continue;
        }
        j += "{\"type\":\"atomic\",\"thread\":" + std::to_string(th) + ",\"kind\":\"" +
             kinds[static_cast<int>(e.kind)] + "\",\"loc\":" + quote(lab.loc(e.addr)) + ",\"order\":\"" +
             order(e.order) + "\",\"clock\":" + clock;
        if (e.kind == op_kind::load || e.kind == op_kind::cas || e.kind == op_kind::exchange ||
            e.kind == op_kind::fetch_add || e.kind == op_kind::fetch_sub)
          j += ",\"read\":" + quote(lab.value(e.read));
        if (e.kind != op_kind::load && e.kind != op_kind::fence) j += ",\"written\":" + quote(lab.value(e.written));
        if (e.kind == op_kind::cas) j += std::string(",\"ok\":") + (e.ok ? "true" : "false");
        j += ",\"state\":" + (k < st.size() ? st[k] : st.back()) + "}";
        ++k;
      }
    };
    // Events after a failure inside the run are the aborted threads unwinding: leave them out.
    std::uint64_t cut = out.f && out.f->clock ? out.f->clock : ~std::uint64_t{0};
    std::vector<std::string> after(states.begin() + 1, states.end());
    if (after.empty()) after.push_back(states[0]);
    emit(sched.trace(), cut, -1, 0, after,
         [&](const event& e) -> const op& { return hist[static_cast<std::size_t>(e.thread)][e.op]; });
    if (!check_events.empty())
      emit(check_events, ~std::uint64_t{0}, check_lane, check_base,
           check_states.empty() ? after : check_states, [&](const event& e) -> const op& { return check_ops[e.op]; });
    if (out.f && out.f->clock) {
      j += std::string(first ? "" : ",") + "{\"type\":\"fail\",\"thread\":" + std::to_string(out.f->thread) +
           ",\"kind\":" + quote(out.f->kind) + ",\"loc\":" + quote(out.f->addr ? lab.loc(out.f->addr) : "") +
           ",\"text\":" + quote(out.f->message) + ",\"clock\":" + std::to_string(out.f->clock + 1) + "}";
    }
    j += "],\"history\":[";
    first = true;
    for (std::size_t i = 0; i < setup.size(); ++i) {
      if (!first) j += ",";
      first = false;
      j += "{\"thread\":-1,\"op\":" + std::to_string(i) + ",\"text\":" + quote(check::describe(setup[i])) +
           ",\"call\":0,\"ret\":0}";
    }
    for (std::size_t t = 0; t < hist.size(); ++t)
      for (std::size_t i = 0; i < hist[t].size(); ++i) {
        const op& o = hist[t][i];
        if (!first) j += ",";
        first = false;
        // An operation cut short by a failure has no response: show only its invocation.
        bool done = o.ret != 0;
        j += "{\"thread\":" + std::to_string(t) + ",\"op\":" + std::to_string(i) +
             ",\"text\":" + quote(done ? check::describe(o) : check::describe_call(o)) +
             ",\"call\":" + (o.call ? std::to_string(o.call) : "null") + ",\"ret\":" + (done ? std::to_string(o.ret) : "null") + "}";
      }
    for (std::size_t i = 0; i < check_ops.size(); ++i) {
      const op& o = check_ops[i];
      j += ",{\"thread\":" + std::to_string(check_lane) + ",\"op\":" + std::to_string(i) +
           ",\"text\":" + quote(check::describe(o)) + ",\"call\":" + std::to_string(check_base + o.call) +
           ",\"ret\":" + std::to_string(check_base + o.ret) + "}";
    }
    j += "],\"verdict\":";
    if (!out.f) {
      j += "{\"kind\":\"pass\"}";
    } else {
      j += "{\"kind\":" + quote(out.f->kind) + ",\"message\":" + quote(out.f->message) +
           ",\"thread\":" + std::to_string(out.f->thread) + ",\"clock\":" + std::to_string(out.f->clock) + ",\"witness\":[";
      // The witness as (thread, op) pairs, so the viewer can match it to history entries.
      for (std::size_t n = 0; n < out.witness.size(); ++n) {
        const op& o = out.history[out.witness[n]];
        std::size_t idx = 0;
        if (o.thread < 0) {
          idx = static_cast<std::size_t>((o.call - 1) / 2);
        } else {
          for (std::size_t i = 0; i < hist[static_cast<std::size_t>(o.thread)].size(); ++i)
            if (hist[static_cast<std::size_t>(o.thread)][i].call + offset == o.call) idx = i;
        }
        j += (n ? "," : "") + std::string("{\"thread\":") + std::to_string(o.thread) + ",\"op\":" + std::to_string(idx) + "}";
      }
      // A failed quiescent check: its last operation (for the ring, the refused push) is the
      // counter-example.
      if (out.f->kind == "quiescent" && !check_ops.empty())
        j += (out.witness.empty() ? "" : ",") + std::string("{\"thread\":") + std::to_string(check_lane) +
             ",\"op\":" + std::to_string(check_ops.size() - 1) + "}";
      j += "]}";
    }
    j += "}";
  }
  return out;
}

}  // namespace

const std::vector<scenario_info>& scenarios() {
  static const std::vector<scenario_info> v = [] {
    std::vector<scenario_info> r;
    for (auto& s : table()) r.push_back(s.info);
    return r;
  }();
  return v;
}

explore_report explore(const std::string& name, const explore_options& o) {
  const scenario* sc = nullptr;
  for (auto& s : table())
    if (s.info.name == name) sc = &s;
  if (!sc) throw std::invalid_argument("unknown scenario: " + name);

  explore_report rep;
  std::optional<outcome> found, first;
  if (o.mode == "dfs") {
    for (int b = 0; b <= o.bound && !found; ++b) {
      dfs_strategy s(b);
      rep.complete = false;
      for (;;) {
        outcome out = run_once(*sc, s, nullptr);
        ++rep.schedules;
        if (!first) first = out;
        if (out.f) {
          found = std::move(out);
          rep.preemptions = b;
          break;
        }
        if (!s.advance()) {
          rep.complete = true;
          break;
        }
        if (rep.schedules >= o.max_schedules) break;
      }
      if (!rep.complete && !found) break;
    }
  } else {
    // Estimate k (steps per execution) for PCT from one plain run.
    std::uint64_t k = 0;
    {
      random_strategy probe(o.seed);
      outcome out = run_once(*sc, probe, nullptr);
      k = out.steps;
    }
    for (std::size_t i = 0; i < o.runs && !found; ++i) {
      std::uint64_t seed = o.seed * 1000003u + i;
      std::unique_ptr<strategy> s;
      if (o.mode == "pct")
        s = std::make_unique<pct_strategy>(seed, sc->info.threads, o.depth, k);
      else if (o.mode == "random")
        s = std::make_unique<random_strategy>(seed);
      else
        throw std::invalid_argument("unknown mode: " + o.mode);
      outcome out = run_once(*sc, *s, nullptr);
      ++rep.schedules;
      if (!first) first = out;
      if (out.f) found = std::move(out);
    }
    rep.complete = !found;
  }
  const outcome& show = found ? *found : *first;
  rep.failed = found.has_value();
  if (found) rep.f = *found->f;
  rep.steps = show.steps;
  if (o.trace) {
    replay_strategy r(show.picks);
    outcome again = run_once(*sc, r, &rep.trace_json);
    if (again.f.has_value() != show.f.has_value())
      throw std::runtime_error("replay of " + name + " did not reproduce the execution");
  }
  return rep;
}

}  // namespace iw::sim
