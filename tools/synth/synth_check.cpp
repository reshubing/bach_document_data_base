// Smoke / correctness driver for the synthetic a.b.c1..c10 workload.
//
// Loads JSON-Lines files produced by gen_synth_dataset, runs
//   sum(c7) over b elements with c3 even, modulo 1e9+7
// both before and after flush, and compares with manifest.json.

#include "BLEND/db/DB.h"
#include "BLEND/db/Transaction.h"
#include "BLEND/memory/DocumentCollectionManager.h"
#include "BLEND/utils/Options.h"
#include "BLEND/utils/types.h"
#include "BLEND/sstable/Version.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace BLEND;
using namespace std::chrono;

#include "tools/synth/synth_schema.h"

static constexpr field_type_t F_A = 0;
static constexpr field_type_t F_B = 1;
static constexpr field_type_t F_C3 = 4;  // a.b.c3
static constexpr field_type_t F_C7 = 8;  // a.b.c7
static constexpr uint64_t kMod = 1000000007ULL;

static void wait_for_flush(DB& db, collection_id_t cid, int max_ms = 600000) {
  const auto start = steady_clock::now();
  while (true) {
    if (db.GetPendingShardCount(cid) == 0) break;
    if (duration_cast<milliseconds>(steady_clock::now() - start).count() > max_ms) {
      std::cerr << "  [warn] wait_for_flush timeout\n";
      break;
    }
    std::this_thread::sleep_for(milliseconds(20));
  }
  const auto idle_start = steady_clock::now();
  while (!db.CompactionsIdle()) {
    if (duration_cast<milliseconds>(steady_clock::now() - idle_start).count() > max_ms) {
      std::cerr << "  [warn] wait_for_flush compaction timeout\n";
      break;
    }
    std::this_thread::sleep_for(milliseconds(50));
  }
  std::this_thread::sleep_for(milliseconds(100));
}

static void force_flush(DB& db, std::shared_ptr<DocumentCollection> col) {
  auto sh = col->get_active_shard();
  bool empty = true;
  {
    std::shared_lock<wp_shared_mutex> lk(sh->mutex);
    empty = sh->doc_id2pool_index->empty();
  }
  if (!empty) db.Memtable->switch_active_shard(col);
  wait_for_flush(db, col->collection_id);
}

struct QueryResult {
  uint64_t selected = 0;
  uint64_t sum = 0;
  double ms = 0;
};

static QueryResult run_query(DB& db, collection_id_t cid) {
  QueryResult out;
  const auto t0 = steady_clock::now();
  auto txn = db.BeginTransaction();
  ValueFilter<int64_t> f{ValueFilterType::EVEN, 0};
  auto sels = txn.QueryElements<int64_t>(cid, F_C3, F_C7, f);
  auto proj = txn.ProjectedElements(cid, sels, {F_C7});
  for (const auto& s : sels) {
    auto it = proj.find(s.doc_id);
    if (it == proj.end() || it->second.empty()) continue;
    for (const auto& v : it->second[0]) {
      if (!v) continue;
      uint64_t x = 0;
      try { x = std::stoull(*v); } catch (...) { continue; }
      out.sum = (out.sum + (x % kMod)) % kMod;
      ++out.selected;
    }
  }
  out.ms = duration_cast<nanoseconds>(steady_clock::now() - t0).count() / 1e6;
  return out;
}

// Streaming bitmap aggregation: same query, but it never materialises the
// selected elements. Applicable at full scale when sum(c7) is exactly
// representable in a double (here values are 0..9 and selected ~5e8).
static QueryResult run_aggregate(DB& db, collection_id_t cid) {
  QueryResult out;
  const auto t0 = steady_clock::now();
  auto txn = db.BeginTransaction();
  ValueFilter<int64_t> f{ValueFilterType::EVEN, 0};
  auto state = txn.StartBitmapFilter<int64_t>(cid, F_C3, F_C7, f);
  auto agg = txn.AggregateBitmapField(cid, state);
  out.selected = agg.count;
  out.sum = static_cast<uint64_t>(std::llround(agg.sum)) % kMod;
  out.ms = duration_cast<nanoseconds>(steady_clock::now() - t0).count() / 1e6;
  return out;
}

static void load_manifest(const std::string& path, uint64_t& docs, uint64_t& selected,
                          uint64_t& sum) {
  std::ifstream f(path);
  std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  auto get = [&](const std::string& key) -> uint64_t {
    auto p = s.find("\"" + key + "\"");
    if (p == std::string::npos) return 0;
    p = s.find(':', p);
    return std::strtoull(s.c_str() + p + 1, nullptr, 10);
  };
  docs = get("docs");
  selected = get("selected_b");
  sum = get("sum_c7_mod");
}

// Find the leaf value of (a_idx, b_idx, leaf_field) inside an entry by walking
// the document tree; used to compute the expected oracle delta for updates.
static bool find_leaf_value(const DocumentEntry& e, field_type_t a_field, uint32_t a_idx,
                            field_type_t b_field, uint32_t b_idx, field_type_t leaf_field,
                            uint64_t& out) {
  auto nth_child = [&](uint16_t parent, field_type_t fid, uint32_t ordinal) -> uint16_t {
    if (parent >= e.json_tree.size()) return static_cast<uint16_t>(-1);
    uint32_t seen = 0;
    for (uint16_t c : e.json_tree[parent]) {
      if (c >= e.json_field_pool.size()) continue;
      if (e.json_field_pool[c].field_type_index != fid) continue;
      bool non_leaf = (c < e.json_tree.size() && !e.json_tree[c].empty());
      if (!non_leaf) continue;
      if (seen == ordinal) return c;
      ++seen;
    }
    return static_cast<uint16_t>(-1);
  };
  uint16_t a = nth_child(0, a_field, a_idx);
  if (a == static_cast<uint16_t>(-1)) return false;
  uint16_t b = nth_child(a, b_field, b_idx);
  if (b == static_cast<uint16_t>(-1)) return false;
  for (uint16_t c : e.json_tree[b]) {
    if (c >= e.json_field_pool.size()) continue;
    const auto& t = e.json_field_pool[c];
    if (t.field_type_index != leaf_field) continue;
    if (t.end == NULL_LEAF_END || t.begin >= t.end || t.end > e.content.size()) return false;
    out = std::strtoull(e.content.substr(t.begin, t.end - t.begin).c_str(), nullptr, 10);
    return true;
  }
  return false;
}

int main(int argc, char** argv) {
  std::string data_dir = "output/synth_data";
  std::string storage = "output/synth_check_db";
  std::string manifest;
  int loaders = 1;
  bool aggregate_only = false;
  std::string plan_path;
  uint64_t expect_count = 0, expect_sum = 0;
  bool verify_plan = false;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--data" && i + 1 < argc) data_dir = argv[++i];
    else if (a == "--storage" && i + 1 < argc) storage = argv[++i];
    else if (a == "--manifest" && i + 1 < argc) manifest = argv[++i];
    else if (a == "--loaders" && i + 1 < argc) loaders = std::max(1, std::atoi(argv[++i]));
    else if (a == "--aggregate-only") aggregate_only = true;
    else if (a == "--plan" && i + 1 < argc) plan_path = argv[++i];
    else if (a == "--expect-count" && i + 1 < argc) expect_count = std::stoull(argv[++i]);
    else if (a == "--expect-sum" && i + 1 < argc) expect_sum = std::stoull(argv[++i]);
    else if (a == "--verify-plan") verify_plan = true;
    else { std::cerr << "unknown option " << a << "\n"; return 2; }
  }
  if (manifest.empty()) manifest = data_dir + "/manifest.json";

  uint64_t exp_docs = 0, exp_selected = 0, exp_sum = 0;
  load_manifest(manifest, exp_docs, exp_selected, exp_sum);
  std::cout << "manifest docs=" << exp_docs << " selected=" << exp_selected
            << " sum=" << exp_sum << "\n";

  if (std::filesystem::exists(storage)) {
    std::cerr << "storage path already exists: " << storage << '\n';
    return 2;
  }
  auto options = std::make_shared<Options>();
  options->STORAGE_DIR = storage;
  options->NUM_OF_COMPACTION_THREAD = 4;
  DB db(options);
  CollectionSchema schema = create_synth_schema();
  collection_id_t cid = db.AddCollection("synth", schema);
  auto col = db.GetCollectionByCollectionId(cid);

  std::vector<std::string> parts;
  for (const auto& e : std::filesystem::directory_iterator(data_dir)) {
    if (e.path().extension() == ".jsonl") parts.push_back(e.path().string());
  }
  std::sort(parts.begin(), parts.end());

  std::atomic<uint64_t> loaded{0};
  const auto t_load = steady_clock::now();
  {
    std::atomic<size_t> next_part{0};
    auto worker = [&]() {
      while (true) {
        size_t pi = next_part.fetch_add(1);
        if (pi >= parts.size()) break;
        std::ifstream in(parts[pi]);
        std::string line;
        auto txn = std::make_unique<Transaction>(db.BeginTransaction());
        int in_batch = 0;
        while (std::getline(in, line)) {
          if (line.empty()) continue;
          doc_id_t did = txn->AddDocument(cid, line);
          if (did == 0 || did == MAXDOCID) continue;
          loaded.fetch_add(1, std::memory_order_relaxed);
          if (++in_batch >= 1000) {
            in_batch = 0;
            txn = std::make_unique<Transaction>(db.BeginTransaction());
          }
        }
      }
    };
    std::vector<std::thread> pool;
    for (int t = 0; t < loaders; ++t) pool.emplace_back(worker);
    for (auto& th : pool) th.join();
  }
  const double load_s =
      duration_cast<milliseconds>(steady_clock::now() - t_load).count() / 1000.0;
  const uint64_t loaded_n = loaded.load();
  std::cout << "loaded=" << loaded_n << " in " << load_s << " s ("
            << (loaded_n / std::max(load_s, 1e-9)) << " docs/s)\n";

  QueryResult mem;
  if (!aggregate_only) {
    mem = run_query(db, cid);
    std::cout << "memory: selected=" << mem.selected << " sum=" << mem.sum
              << " time=" << mem.ms << " ms\n";
  }
  auto agg_mem = run_aggregate(db, cid);
  std::cout << "aggregate(memory): selected=" << agg_mem.selected
            << " sum=" << agg_mem.sum << " time=" << agg_mem.ms << " ms\n";
  const bool mem_ok = aggregate_only || (mem.selected == exp_selected && mem.sum == exp_sum);
  const bool agg_mem_ok =
      (agg_mem.selected == exp_selected && agg_mem.sum == exp_sum);

  // ---------- positional local-update regression ----------
  bool update_ok = plan_path.empty() ? false : true;
  if (plan_path.empty()) {
    std::shared_ptr<DocumentEntry> entry;
    {
      auto txn = db.BeginTransaction();
      entry = txn.GetDocument(col.get(), 1, MAXTIME);
    }
    uint64_t old_c3 = 0, old_c7 = 0;
  if (loaded_n == exp_docs && entry &&
      find_leaf_value(*entry, F_A, 0, F_B, 0, F_C3, old_c3) &&
        find_leaf_value(*entry, F_A, 0, F_B, 0, F_C7, old_c7)) {
      const uint64_t old_even = ((old_c3 % 2) == 0) ? 1 : 0;
      const uint64_t old_contrib = old_even ? (old_c7 % kMod) : 0;
      const uint64_t new_c7 = 9;

      // Step 1: c3 := 0 (even) -> the element enters the selection with old c7.
      const uint64_t s1 = (exp_sum + kMod + (old_c7 % kMod) - old_contrib) % kMod;
      const uint64_t n1 = exp_selected + (old_even ? 0 : 1);
      {
        auto txn = db.BeginTransaction();
        txn.UpdateDocumentAtPath(cid, 1, 0, 0, F_C3, 0);
      }
      auto a1 = run_aggregate(db, cid);
      std::cout << "after c3->even: selected=" << a1.selected << " sum=" << a1.sum
                << " expected=" << n1 << "/" << s1 << "\n";
      const bool ok1 = (a1.selected == n1 && a1.sum == s1);

      // Step 2: c7 := 9 while c3 is even -> contribution becomes 9.
      const uint64_t s2 = (s1 + kMod + new_c7 - (old_c7 % kMod)) % kMod;
      const uint64_t n2 = n1;
      {
        auto txn = db.BeginTransaction();
        txn.UpdateDocumentAtPath(cid, 1, 0, 0, F_C7, new_c7);
      }
      auto a2 = run_aggregate(db, cid);
      std::cout << "after c7 update: selected=" << a2.selected << " sum=" << a2.sum
                << " expected=" << n2 << "/" << s2 << "\n";
      const bool ok2 = (a2.selected == n2 && a2.sum == s2);

      // Step 3: c3 := 1 (odd) -> the element leaves the selection again.
      const uint64_t s3 = (s2 + kMod - new_c7) % kMod;
      const uint64_t n3 = n2 - 1;
      {
        auto txn = db.BeginTransaction();
        txn.UpdateDocumentAtPath(cid, 1, 0, 0, F_C3, 1);
      }
      auto a3 = run_aggregate(db, cid);
      std::cout << "after c3->odd:  selected=" << a3.selected << " sum=" << a3.sum
                << " expected=" << n3 << "/" << s3 << "\n";
      const bool ok3 = (a3.selected == n3 && a3.sum == s3);

      // After flushing the update versions, the disk path must agree too.
      force_flush(db, col);
      auto after_flush = run_aggregate(db, cid);
      std::cout << "after flush:      selected=" << after_flush.selected
                << " sum=" << after_flush.sum << " expected=" << n3 << "/" << s3 << "\n";
      const bool ok_flush = (after_flush.selected == n3 && after_flush.sum == s3);
      update_ok = ok1 && ok2 && ok3 && ok_flush;
      exp_selected = n3;
      exp_sum = s3;
    }
  }

  force_flush(db, col);
  QueryResult disk;
  if (!aggregate_only) {
    disk = run_query(db, cid);
    std::cout << "disk:   selected=" << disk.selected << " sum=" << disk.sum
              << " time=" << disk.ms << " ms\n";
  }
  auto agg_disk = run_aggregate(db, cid);
  std::cout << "aggregate(disk):   selected=" << agg_disk.selected
            << " sum=" << agg_disk.sum << " time=" << agg_disk.ms << " ms\n";
  const bool disk_ok = aggregate_only || (disk.selected == exp_selected && disk.sum == exp_sum);
  const bool agg_disk_ok =
      (agg_disk.selected == exp_selected && agg_disk.sum == exp_sum);

  std::cout << (mem_ok ? "[PASS] memory query matches manifest"
                       : "[FAIL] memory query mismatch")
            << "\n";
  std::cout << (disk_ok ? "[PASS] disk query matches manifest"
                        : "[FAIL] disk query mismatch")
            << "\n";
  std::cout << (loaded_n == exp_docs ? "[PASS]" : "[FAIL]")
            << " loaded docs " << loaded_n << " vs manifest " << exp_docs << "\n";
  std::cout << (agg_mem_ok ? "[PASS] memory aggregate matches manifest"
                           : "[FAIL] memory aggregate mismatch")
            << "\n";
  std::cout << (agg_disk_ok ? "[PASS] disk aggregate matches manifest"
                            : "[FAIL] disk aggregate mismatch")
            << "\n";
  std::cout << (update_ok ? "[PASS] positional updates match adjusted oracle"
                          : "[FAIL] positional updates mismatch")
            << "\n";
  bool plan_ok = true;
  if (!plan_path.empty()) {
    std::ifstream pf(plan_path);
    std::string line;
    uint64_t applied = 0;
    uint64_t verified = 0, mismatches = 0, other_changes = 0;
    auto get_u64 = [](const std::string& s, const char* key) -> uint64_t {
      auto p = s.find(std::string("\"") + key + "\"");
      if (p == std::string::npos) return 0;
      p = s.find(':', p);
      return p == std::string::npos ? 0 : std::strtoull(s.c_str() + p + 1, nullptr, 10);
    };
    auto get_str = [](const std::string& s, const char* key) -> std::string {
      auto p = s.find(std::string("\"") + key + "\"");
      if (p == std::string::npos) return {};
      p = s.find(':', p);
      auto q1 = s.find('"', p);
      auto q2 = s.find('"', q1 + 1);
      if (q1 == std::string::npos || q2 == std::string::npos) return {};
      return s.substr(q1 + 1, q2 - q1 - 1);
    };
    while (std::getline(pf, line)) {
      if (line.empty()) continue;
      doc_id_t d = static_cast<doc_id_t>(get_u64(line, "doc_id"));
      uint32_t ai = static_cast<uint32_t>(get_u64(line, "a"));
      uint32_t bi = static_cast<uint32_t>(get_u64(line, "b"));
      std::string f = get_str(line, "field");
      uint64_t v = get_u64(line, "value");
      if (d == 0 || f.size() < 2 || f[0] != 'c') continue;
      field_type_t fid = static_cast<field_type_t>(1 + std::atoi(f.c_str() + 1));
      std::vector<std::optional<int64_t>> before;
      if (verify_plan) {
        auto txn = db.BeginTransaction();
        before = txn.GetDocFieldValues<int64_t>(cid, d, fid);
      }
      auto txn = db.BeginTransaction();
      txn.UpdateDocumentAtPath(cid, d, ai, bi, fid, v);
      ++applied;
      if (verify_plan) {
        auto txn2 = db.BeginTransaction();
        auto after = txn2.GetDocFieldValues<int64_t>(cid, d, fid);
        const size_t elem = static_cast<size_t>(ai) * 10 + bi;
        ++verified;
        if (elem >= after.size() || !after[elem] ||
            static_cast<uint64_t>(*after[elem]) != v) {
          ++mismatches;
          if (mismatches <= 5)
            std::cerr << "  [verify] target mismatch u=" << applied << " doc=" << d
                      << " a=" << ai << " b=" << bi << " field=" << (int)fid
                      << " value=" << v << "\n";
        }
        if (before.size() == after.size()) {
          for (size_t k = 0; k < before.size(); ++k) {
            if (k == elem) continue;
            if (before[k] != after[k]) ++other_changes;
          }
        }
      }
    }
    if (verify_plan)
      std::cout << "plan verify: applied=" << verified << " target_mismatches="
                << mismatches << " other_element_changes=" << other_changes << "\n";
    auto after_plan = run_aggregate(db, cid);
    plan_ok = (after_plan.selected == expect_count && after_plan.sum == expect_sum);
    std::cout << "plan: applied=" << applied << " observed=" << after_plan.selected
              << "/" << after_plan.sum << " expected=" << expect_count << "/"
              << expect_sum << " -> " << (plan_ok ? "PASS" : "FAIL") << "\n";
  }
  return (mem_ok && disk_ok && agg_mem_ok && agg_disk_ok && update_ok &&
          plan_ok && loaded_n == exp_docs) ? 0 : 1;
}
