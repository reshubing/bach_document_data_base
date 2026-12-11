// 按列局部复制的正确性实验。
// 默认采用整值复制；BLEND_PARTIAL_COLUMN_UPDATE=1 时，内存版本复制补丁涉及的列，
// 其他列的非空值引用已有字节片段，刷盘时仍写入完整值。
// 两种模式跑同一组场景，检查点读、过滤、聚合、落盘后读取是否一致。
#include "BLEND/db/DB.h"
#include "BLEND/db/Transaction.h"
#include "BLEND/memory/DocumentCollectionManager.h"
#include "BLEND/utils/Options.h"
#include "BLEND/utils/types.h"
#include "tools/generated_customer_orders_schema.h"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <thread>
#include <vector>
#include <iostream>
#include <sstream>
#include <string>

using namespace BLEND;

static const field_type_t F_C_ID = 0;
static const field_type_t F_C_BALANCE = 4;
static const field_type_t F_C_PAYCNT = 6;
static const field_type_t F_C_EXTRA_02 = 29;
static const field_type_t F_C_STATE = 19;
static const field_type_t F_C_ORDERS = 44;
static const field_type_t F_O_ID = 45;
static const field_type_t F_OL_NUMBER = 67;
static const field_type_t F_OL_QUANTITY = 70;
// DIAG: added 2026-12-05 for thesis-team diagnosis, removable
// Based on src/Transaction.cpp sha256 54276b50
static const field_type_t F_C_ADDRESSES = 13;
static const field_type_t F_C_ADDRESS_ID = 14;
static const field_type_t F_C_CITY = 18;
static const uint32_t NULL_END = static_cast<uint32_t>(static_cast<uint16_t>(-1));

static int g_passed = 0, g_failed = 0;
#define TCHECK(cond, msg) do { \
    if (cond) { std::cout << "  [PASS] " << msg << std::endl; g_passed++; } \
    else { std::cerr << "  [FAIL] " << msg << std::endl; g_failed++; } \
} while(0)

// DIAG: added 2026-12-05 for thesis-team diagnosis, removable
// Based on src/Transaction.cpp sha256 431f0519
// 失败身份记录：用于 E7「失败集合的集合相等性」判定。
// TCHECK 宏只打印 msg 不含 doc 身份，而 partial 的失败消息文本完全重复，
// 仅凭消息做 diff 无法检测"失败对象被置换但总数不变"。
// 这里在不改动任何 TCHECK 调用点的前提下，额外记录 (阶段, round, doc, 失败项)。
static std::vector<std::string> g_fail_identity;
static void record_fail_identity(const char* stage, int round, int doc,
                                 bool bal_ok, bool disc_ok, bool ex2_ok,
                                 bool orders_ok, bool qty_ok) {
    if (bal_ok && disc_ok && ex2_ok && orders_ok && qty_ok) return;
    std::string id = "IDENT ";
    id += stage;
    id += ":r" + std::to_string(round);
    id += ":d" + std::to_string(doc);
    id += ":";
    if (!bal_ok)    id += "BAL,";
    if (!disc_ok)   id += "DISC,";
    if (!ex2_ok)    id += "EX2,";
    if (!orders_ok) id += "ORDERS,";
    if (!qty_ok)    id += "QTY,";
    if (!id.empty() && id.back() == ',') id.pop_back();
    g_fail_identity.push_back(id);
}

static bool partial_mode() { return DocumentEntry::partial_column_updates_enabled(); }

static std::string make_customer(int64_t c_id, double balance, const std::string& extra2, int n_orders) {
    std::ostringstream oss;
    oss << "{\"c_id\":" << c_id
        << ",\"c_discount\":0.1"
        << ",\"c_credit\":\"GC\""
        << ",\"c_balance\":" << balance
        << ",\"c_payment_cnt\":0"
        << ",\"c_addresses\":[{\"c_address_id\":1,\"c_street_1\":\"s1\",\"c_city\":\"city\",\"c_state\":\"SX\"}]"
        << ",\"c_extra_001\":\"e1\""
        << ",\"c_extra_002\":\"" << extra2 << "\""
        << ",\"c_orders\":[";
    for (int i = 0; i < n_orders; ++i) {
        if (i) oss << ",";
        oss << "{\"o_id\":" << (i + 1) << ",\"o_carrier_id\":2,\"o_ol_cnt\":1,"
            << "\"o_orderline\":[{\"ol_number\":1,\"ol_quantity\":" << (5 + i)
            << ",\"ol_amount\":99.9}]}";
    }
    oss << "]}";
    return oss.str();
}

static std::string make_balance_patch(int64_t c_id, double balance) {
    std::ostringstream oss;
    oss << "{\"c_id\":" << c_id << ",\"c_balance\":" << balance << "}";
    return oss.str();
}

static bool leaf_value(const DocumentEntry& e, field_type_t fid, std::string& out) {
    if (e.json_tree.empty()) return false;
    for (uint16_t c : e.json_tree[0]) {
        if (c >= e.json_field_pool.size()) continue;
        if (e.json_field_pool[c].field_type_index != fid) continue;
        if (c < e.json_tree.size() && !e.json_tree[c].empty()) continue;
        if (e.json_field_pool[c].end == NULL_END) return false;
        out = e.read_leaf_value(e.json_field_pool[c]);
        return true;
    }
    return false;
}

// DIAG: added 2026-12-05 for thesis-team diagnosis, removable
// Based on src/Transaction.cpp sha256 54276b50
// 诊断（不是断言）：打印根节点下某 field_id 的**全部**子节点，用于区分
//   (i) 同一字段在根下存在多叶（含 null 叶）
//   (ii) 引用型叶的 begin/end/ref_set 状态
// 现有多叶定位器 leaf_value() 遇到第一个 null 叶即 return false，会掩盖
// “值其实存在但被 null 叶挡住”的情况，故此处逐一枚举。
static void diag_field_nodes(const DocumentEntry& e, field_type_t fid,
                             const char* tag, doc_id_t did) {
    if (e.json_tree.empty()) {
        std::cerr << "    [diag-multi] " << tag << " doc=" << did
                  << " json_tree empty\n";
        return;
    }
    size_t hits = 0;
    for (uint16_t c : e.json_tree[0]) {
        if (c >= e.json_field_pool.size()) continue;
        const TreePointEntry& tp = e.json_field_pool[c];
        if (tp.field_type_index != fid) continue;
        bool is_container = (c < e.json_tree.size() && !e.json_tree[c].empty());
        bool is_null = (tp.end == NULL_END);
        bool inherited = tp.end == REF_LEAF_END;
        std::cerr << "    [diag-multi] " << tag << " doc=" << did
                  << " child#" << hits
                  << " idx=" << c
                  << " begin=" << tp.begin
                  << " end=" << tp.end
                  << " null=" << is_null
                  << " container=" << is_container
                  << " inherited=" << inherited
                  << " value='" << (is_null ? std::string() : e.read_leaf_value(tp)) << "'"
                  << " content_len=" << e.local_content().size()
                  << "\n";
        ++hits;
    }
    if (hits == 0) {
        std::cerr << "    [diag-multi] " << tag << " doc=" << did
                  << " no node with field_id=" << fid << "\n";
    } else if (hits > 1) {
        std::cerr << "    [diag-multi] " << tag << " doc=" << did
                  << " ** MULTI-LEAF: " << hits << " nodes for field_id=" << fid
                  << " **\n";
    }
}

static size_t count_orders(const DocumentEntry& e) {
    size_t n = 0;
    for (uint16_t node : e.positions_by_field_id.size() > F_C_ORDERS
                            ? e.positions_by_field_id[F_C_ORDERS]
                            : std::vector<size_t>{}) {
        if (node < e.json_tree.size() && !e.json_tree[node].empty()) ++n;
    }
    return n;
}

static bool order_quantity(const DocumentEntry& e, uint32_t pk, std::string& out) {
    for (uint16_t node : e.positions_by_field_id[F_C_ORDERS]) {
        if (e.json_field_pool[node].begin != pk) continue;
        if (node >= e.json_tree.size()) return false;
        for (uint16_t ol : e.json_tree[node]) {
            if (e.json_field_pool[ol].field_type_index != 66) continue;
            if (ol >= e.json_tree.size()) continue;
            for (uint16_t leaf : e.json_tree[ol]) {
                if (e.json_field_pool[leaf].field_type_index != F_OL_QUANTITY) continue;
                out = e.read_leaf_value(e.json_field_pool[leaf]);
                return true;
            }
        }
    }
    return false;
}

static void check_partial_storage(const DocumentEntry& e) {
    std::string disc;
    TCHECK(leaf_value(e, 1, disc) && std::fabs(std::stod(disc) - 0.1) < 1e-9,
           "storage: untouched discount is readable");
    const auto& discount = e.json_field_pool[e.positions_by_field_id.at(1).at(0)];
    TCHECK((discount.end == REF_LEAF_END) == partial_mode(), "storage: untouched discount uses expected representation");
}

static bool wait_for_flush(DB& db, collection_id_t cid) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        if (db.CompactionsIdle() && db.GetPendingShardCount(cid) == 0) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

int main() {
    const bool partial = partial_mode();
    const std::string storage_dir = partial ? "./output/test_column_update_partial"
                                            : "./output/test_column_update_full";
    std::cout << "==== test_column_update: mode=" << (partial ? "partial-column" : "full-copy")
              << " ====" << std::endl;
    if (system(("rm -rf " + storage_dir + " 2>/dev/null").c_str()) != 0) {}

    auto options = std::make_shared<Options>();
    options->STORAGE_DIR = storage_dir;
    options->MEMTABLE_SIZE = 8 * 1024 * 1024;
    options->MEM_TABLE_MAX_SIZE = options->MEMTABLE_SIZE;
    options->NUM_OF_COMPACTION_THREAD = (std::getenv("TEST_SEQ") ? 1 : 2);

    int ret = 0;
    {
        DB db(options);
        auto schema = create_customer_orders_schema();
        collection_id_t cid = db.AddCollection("customer_orders", schema);
        auto collection = db.GetCollectionByCollectionId(cid);

        const int kDocs = 64;
        const int kRounds = 3;
        const double first_balance = 5000.0;
        const double final_balance = first_balance + kRounds - 1;
        std::vector<doc_id_t> ids;
        for (int i = 0; i < kDocs; ++i) {
            auto txn = db.BeginTransaction();
            ids.push_back(txn.AddDocument(cid, make_customer(i, 1000.0 + i, "e2", 2)));
        }
        db.Memtable->switch_active_shard(collection);

        const char* ord_qty_old = "5";
        size_t update_local_value_bytes = 0;
        for (int round = 0; round < kRounds; ++round) {
            const double new_balance = first_balance + round;
            for (int i = 0; i < kDocs; ++i) {
                auto txn = db.BeginTransaction();
                txn.UpdateDocument(cid, make_balance_patch(i, new_balance + i));
            }
            for (int i = 0; i < kDocs; ++i) {
                auto e = collection->get_document_entry(ids[i], MAXTIME);
                TCHECK(e != nullptr, "update round: entry exists");
                if (!e) continue;
                update_local_value_bytes += e->local_content().size();
                std::string bal, disc, ex2, qty;
                bool has_bal = leaf_value(*e, F_C_BALANCE, bal);
                bool has_disc = leaf_value(*e, 1, disc);
                bool has_ex2 = leaf_value(*e, F_C_EXTRA_02, ex2);
                const bool bal_ok = has_bal &&
                    std::fabs(std::stod(bal) - (new_balance + i)) < 1e-9;
                const bool disc_ok = has_disc && std::fabs(std::stod(disc) - 0.1) < 1e-9;
                const bool ex2_ok = has_ex2 && ex2 == "e2";
                const bool orders_ok = (count_orders(*e) == 2);
                const bool qty_ok = order_quantity(*e, 0, qty) && qty == ord_qty_old;
                TCHECK(bal_ok, "update round: updated c_balance visible");
                TCHECK(disc_ok, "update round: untouched c_discount readable");
                if (!disc_ok && i == 0) {
                    std::cerr << "    [diag] disc_found=" << has_disc << " value='" << disc
                              << "' owner=" << !e->inherited_values.empty()
                              << " content_len=" << e->local_content().size() << "\n";
                }
                TCHECK(ex2_ok, "update round: untouched c_extra_002 readable");
                TCHECK(orders_ok, "update round: untouched c_orders keeps 2 elements");
                TCHECK(qty_ok, "update round: untouched nested ol_quantity readable");
                // DIAG: added 2026-12-05 for thesis-team diagnosis, removable
                record_fail_identity("round", round, i,
                                     bal_ok, disc_ok, ex2_ok, orders_ok, qty_ok);
                if (i == 0 && round == 0) check_partial_storage(*e);
            }
            db.Memtable->switch_active_shard(collection);
        }

        // 落盘后从 SSTable 读回的必须与内存一致。
        // DIAG: added 2026-12-05 for thesis-team diagnosis, removable
        // Based on src/Transaction.cpp sha256 54276b50
        TCHECK(wait_for_flush(db, cid), "flush: all pending shards published");
        const auto stats = db.GetCompactionStats();
        std::cout << "column-metrics update_local_value_bytes=" << update_local_value_bytes
                  << " flushes=" << stats.flushes
                  << " flush_output_bytes=" << stats.flush_output_bytes << '\n';
        int diag_flush_count = 0;
        for (int i = 0; i < kDocs; ++i) {
            auto txn = db.BeginReadOnlyTransaction();
            auto doc = txn.GetDocument(collection.get(), ids[i], MAXTIME);
            TCHECK(doc != nullptr, "after flush: document readable from disk");
            if (doc) {
                std::string disc, ex2, bal;
                bool disc_ok = leaf_value(*doc, 1, disc) &&
                               std::fabs(std::stod(disc) - 0.1) < 1e-9;
                bool ex2_ok = leaf_value(*doc, F_C_EXTRA_02, ex2) && ex2 == "e2";
                const bool has_bal = leaf_value(*doc, F_C_BALANCE, bal);
                bool bal_ok = has_bal &&
                              std::fabs(std::stod(bal) - (final_balance + i)) < 1e-6;
                TCHECK(bal_ok, "after flush: updated c_balance present");
                // DIAG: added 2026-12-05 for thesis-team diagnosis, removable
                // Based on src/Transaction.cpp sha256 54276b50
                // 原条件 `i == 0` 只能覆盖 doc 0，失败发生在其它文档时看不到诊断。
                // 放宽到“所有失败文档，最多 3 条”，并对该字段枚举全部子节点。
                if (!bal_ok && diag_flush_count < 3) {
                    ++diag_flush_count;
                    std::cerr << "  [diag-flush] doc i=" << i << " doc_id=" << ids[i]
                              << " leaf=" << has_bal << " val='" << bal << "' expect="
                              << (final_balance + i) << " pool=" << doc->json_field_pool.size()
                              << " content='" << doc->content << "'\n";
                    diag_field_nodes(*doc, F_C_BALANCE, "flush-c_balance", ids[i]);
                }
                TCHECK(disc_ok, "after flush: untouched c_discount present");
                TCHECK(ex2_ok, "after flush: untouched c_extra_002 present");
                // DIAG: added 2026-12-05 for thesis-team diagnosis, removable
                record_fail_identity("flush", 0, i,
                                     bal_ok, disc_ok, ex2_ok, true, true);
            } else {
                // 文档整体读不出：以 BAL 标记身份，保证 E7 能检测到该对象失败
                record_fail_identity("flush", 0, i, false, false, false, true, true);
            }
        }

        // 过滤 + 聚合：局部复制不应改变查询选择。
        {
            auto txn = db.BeginReadOnlyTransaction();
            HierarchicalAggregatePlan plan;
            plan.granularity_field_id = ROOT_GRANULARITY;
            plan.predicates = {{F_C_BALANCE, ValueFilterType::GREATER_THAN, 0.0, {}}};
            plan.aggregates = {{F_C_ORDERS, GroupAggregateOp::COUNT}, {F_C_BALANCE, GroupAggregateOp::SUM}};
            auto result = txn.ExecuteBitmapChain(cid, plan);
            double docs = 0.0, sum = 0.0;
            for (const auto& kv : result.groups) {
                if (kv.second.values.size() >= 2) {
                    docs += kv.second.values[0];
                    sum += kv.second.values[1];
                }
            }
            TCHECK(docs == kDocs * 2, "aggregate: c_orders count matches 2 per document");
            TCHECK(sum > 0, "aggregate: balance sum is positive");
        }

        {
            auto txn = db.BeginTransaction();
            txn.UpdateDocument(cid, R"({"c_id":0,"c_orders":[{"o_id":1,"o_orderline":[{"ol_number":1,"ol_quantity":9}]}]})");
        }
        auto entry = collection->get_document_entry(ids[0], MAXTIME);
        TCHECK(entry != nullptr, "nested patch: version present");
        if (entry) {
            std::string first, second;
            TCHECK(order_quantity(*entry, 0, first) && first == "9", "nested patch: A quantity updated");
            TCHECK(order_quantity(*entry, 1, second) && second == "6", "nested patch: B quantity retained");
            size_t quantities = 0, amounts = 0;
            for (const auto& node : entry->json_field_pool) {
                if (node.end == NULL_LEAF_END) continue;
                if (node.field_type_index == F_OL_QUANTITY && node.end != REF_LEAF_END) ++quantities;
                if (node.field_type_index == 71 && (node.end == REF_LEAF_END) == partial) ++amounts;
            }
            TCHECK(quantities == 2, "nested patch: both quantities stored locally");
            TCHECK(amounts == 2, "nested patch: amounts use expected representation");
        }
        db.Memtable->switch_active_shard(collection);
        TCHECK(wait_for_flush(db, cid), "nested patch: flush published");
        auto reader = db.BeginReadOnlyTransaction();
        auto persisted = reader.GetDocument(collection.get(), ids[0], MAXTIME);
        std::string first, second;
        TCHECK(persisted && order_quantity(*persisted, 0, first) && first == "9" &&
               order_quantity(*persisted, 1, second) && second == "6", "nested patch: quantities survive flush");
    }

    // DIAG: added 2026-12-05 for thesis-team diagnosis, removable
    // Based on src/Transaction.cpp sha256 54276b50
    // ---------------------------------------------------------------------
    // 用例: 同一父 c_addresses 下多个元素共享同一子字段 c_city(field_id=18)。
    // 目的: 现有 c_orders 结构中每个子字段 field_id 互不相同 (45/46/47/66)，
    //       按 field_id 排序时不会并列；c_addresses 下的 c_city 在多个元素间
    //       field_id 相同，若合并/排序仅按 field_id 而不再区分实例，顺序会退化。
    // 断言: 两个元素必须分别读回 "A" / "B"，且元素数为 2；落盘后仍成立。
    // ---------------------------------------------------------------------
    {
        std::cout << "\n---- scenario: multi-sibling same-field under c_addresses ----"
                  << std::endl;
        auto mk_addr_customer = [](int64_t c_id) {
            std::ostringstream oss;
            oss << "{\"c_id\":" << c_id
                << ",\"c_discount\":0.1"
                << ",\"c_balance\":1000.0"
                << ",\"c_addresses\":["
                << "{\"c_address_id\":1,\"c_city\":\"A\"},"
                << "{\"c_address_id\":2,\"c_city\":\"B\"}"
                << "]}";
            return oss.str();
        };
        auto read_cities = [](const DocumentEntry& e, std::vector<std::string>& out,
                              std::vector<uint32_t>& ids_out) {
            out.clear();
            ids_out.clear();
            if (e.json_tree.empty()) return;
            for (uint16_t node : e.json_tree[0]) {
                if (node >= e.json_field_pool.size()) continue;
                if (e.json_field_pool[node].field_type_index != F_C_ADDRESSES) continue;
                if (node >= e.json_tree.size()) continue;
                for (uint16_t child : e.json_tree[node]) {
                    if (child >= e.json_field_pool.size()) continue;
                    if (e.json_field_pool[child].field_type_index != F_C_CITY) continue;
                    if (child < e.json_tree.size() && !e.json_tree[child].empty()) continue;
                    if (e.json_field_pool[child].end == NULL_END) {
                        out.push_back(std::string());
                    } else {
                        out.push_back(e.read_leaf_value(e.json_field_pool[child]));
                    }
                    // 同一元素下的 c_address_id，用于配对验证
                    uint32_t aid = 0;
                    for (uint16_t sib : e.json_tree[node]) {
                        if (sib >= e.json_field_pool.size()) continue;
                        if (e.json_field_pool[sib].field_type_index != F_C_ADDRESS_ID) continue;
                        if (e.json_field_pool[sib].end == NULL_END) continue;
                        try { aid = static_cast<uint32_t>(std::stoul(e.read_leaf_value(e.json_field_pool[sib]))); }
                        catch (...) { aid = 0; }
                        break;
                    }
                    ids_out.push_back(aid);
                    break; // 每个地址元素只取第一个 c_city
                }
            }
        };

        const std::string addr_dir = "./output/test_column_update_addrs";
        if (system(("rm -rf " + addr_dir + " 2>/dev/null").c_str()) != 0) {}
        {
            auto aopts = std::make_shared<Options>();
            aopts->STORAGE_DIR = addr_dir;
            aopts->MEMTABLE_SIZE = 8 * 1024 * 1024;
            aopts->MEM_TABLE_MAX_SIZE = aopts->MEMTABLE_SIZE;
            aopts->NUM_OF_COMPACTION_THREAD = 1;
            DB adb(aopts);
            auto aschema = create_customer_orders_schema();
            collection_id_t acid = adb.AddCollection("customer_orders", aschema);
            auto acoll = adb.GetCollectionByCollectionId(acid);

            doc_id_t adid = 0;
            {
                auto txn = adb.BeginTransaction();
                adid = txn.AddDocument(acid, mk_addr_customer(1));
            }
            adb.Memtable->switch_active_shard(acoll);

            // 只更新 c_balance，完全不触碰 c_addresses
            {
                auto txn = adb.BeginTransaction();
                txn.UpdateDocument(acid, make_balance_patch(1, 2000.0));
            }

            auto e = acoll->get_document_entry(adid, MAXTIME);
            TCHECK(e != nullptr, "addr: entry exists after untouched-column update");
            if (e) {
                std::vector<std::string> cities;
                std::vector<uint32_t> aids;
                read_cities(*e, cities, aids);
                diag_field_nodes(*e, F_C_CITY, "addr-c_city", adid);
                TCHECK(cities.size() == 2, "addr: c_addresses has 2 elements");
                bool pair_ok = cities.size() == 2 && aids.size() == 2;
                if (pair_ok) {
                    // 期望 id=1 -> "A", id=2 -> "B"
                    for (size_t k = 0; k < 2; ++k) {
                        const std::string want = (aids[k] == 1) ? "A" : (aids[k] == 2 ? "B" : "?");
                        if (want == "?" || cities[k] != want) pair_ok = false;
                    }
                }
                TCHECK(pair_ok, "addr: each c_city matches its own c_address_id (1->A, 2->B)");
                TCHECK(cities.size() == 2 && cities[0] == "A" && cities[1] == "B",
                       "addr: c_city reads back in element order as [A, B]");
                std::string bal;
                TCHECK(leaf_value(*e, F_C_BALANCE, bal) && std::fabs(std::stod(bal) - 2000.0) < 1e-9,
                       "addr: updated c_balance visible while c_addresses untouched");
            }

            // 落盘后再读，断言仍须成立
            adb.Memtable->switch_active_shard(acoll);
            TCHECK(wait_for_flush(adb, acid), "addr: all pending shards published");
            {
                auto txn = adb.BeginReadOnlyTransaction();
                auto doc = txn.GetDocument(acoll.get(), adid, MAXTIME);
                TCHECK(doc != nullptr, "addr after flush: document readable from disk");
                if (doc) {
                    std::vector<std::string> cities;
                    std::vector<uint32_t> aids;
                    read_cities(*doc, cities, aids);
                    diag_field_nodes(*doc, F_C_CITY, "addr-flush-c_city", adid);
                    TCHECK(cities.size() == 2, "addr after flush: c_addresses has 2 elements");
                    TCHECK(cities.size() == 2 && cities[0] == "A" && cities[1] == "B",
                           "addr after flush: c_city reads back as [A, B]");
                }
            }
        }
        if (system(("rm -rf " + addr_dir + " 2>/dev/null").c_str()) != 0) {}
    }

    system(("rm -rf " + storage_dir + " 2>/dev/null").c_str());
    // DIAG: added 2026-12-05 for thesis-team diagnosis, removable
    // 失败身份逐条输出（每行一条），供 E7 用 `grep '^IDENT' | sort` 做集合比对。
    std::cerr << "==== FAIL-IDENTITY begin (" << g_fail_identity.size() << " entries) ===="
              << std::endl;
    for (const auto& s : g_fail_identity) std::cerr << s << "\n";
    std::cerr << "==== FAIL-IDENTITY end ====" << std::endl;
    std::cout << "\n==== test_column_update summary: " << g_passed << " passed, "
              << g_failed << " failed ====" << std::endl;
    ret = (g_failed == 0) ? 0 : 1;
    return ret;
}
