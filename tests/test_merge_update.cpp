/**
 * test_merge_update.cpp — 局部更新合并完整树 单元测试
 *
 * 验证 UpdateDocument 的"合并旧版本完整树"逻辑：
 *   1) PAYMENT 类局部更新（只改顶层标量，不触及 c_orders）后，新版本仍保留完整的
 *      c_orders lca 结构（元素个数/pk 不变），被更新叶子=新值，未触及叶子=旧值。
 *   2) DELIVERY 类局部更新（新增一个 c_orders 元素）后，c_orders lca = 旧元素 ∪ 新元素
 *      （如 [0,1] + [2] => [0,1,2]），新元素的 update 叶子=新值，缺失的 schema 叶子=null。
 *
 * 构建：见 CMakeLists.txt 的 test_merge_update 目标。
 */

#include "BLEND/db/DB.h"
#include "BLEND/db/Transaction.h"
#include "BLEND/memory/DocumentCollectionManager.h"
#include "BLEND/sstable/DocumentSSTableParser.h"
#include "BLEND/utils/Options.h"
#include "BLEND/utils/types.h"

#include <chrono>
#include <cmath>
#include <iostream>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>
#include <sstream>
#include <cstdlib>

#include "tools/generated_customer_orders_schema.h"

using namespace BLEND;

// ---- 字段 id 常量（与 generated_customer_orders_schema.h 一致）----
static const field_type_t F_C_ID       = 0;
static const field_type_t F_C_DISCOUNT = 1;
static const field_type_t F_C_BALANCE  = 4;
static const field_type_t F_C_YTD      = 5;
static const field_type_t F_C_PAYCNT   = 6;
static const field_type_t F_C_STATE    = 19;
static const field_type_t F_C_PHONE    = 24;
static const field_type_t F_C_EXTRA_02 = 29;
static const field_type_t F_C_ORDERS   = 44;
static const field_type_t F_O_ID       = 45;
static const field_type_t F_O_CARRIER  = 46;
static const field_type_t F_O_OL_CNT   = 47;
static const field_type_t F_O_ORDERLINE= 66;
static const field_type_t F_OL_NUMBER  = 67;

static const uint32_t NULL_END = static_cast<uint32_t>(static_cast<uint16_t>(-1));

static int g_passed = 0, g_failed = 0;
#define TCHECK(cond, msg) do { \
    if (cond) { std::cout << "  [PASS] " << msg << std::endl; g_passed++; } \
    else { std::cerr << "  [FAIL] " << msg << std::endl; g_failed++; } \
} while(0)

// ---- JSON 构造 ----
static std::string make_full_customer(int64_t c_id, int n_orders) {
    std::ostringstream oss;
    oss << "{\"c_id\":" << c_id
        << ",\"c_discount\":0.1"
        << ",\"c_credit\":\"GC\""
        << ",\"c_credit_lim\":1000.0"
        << ",\"c_balance\":5000.0"
        << ",\"c_ytd_payment\":0.0"
        << ",\"c_payment_cnt\":0"
        << ",\"c_delivery_cnt\":0"
        << ",\"c_since\":\"2025-01-01\""
        << ",\"c_data\":\"data\""
        << ",\"c_name_first\":\"John\""
        << ",\"c_name_middle\":\"M\""
        << ",\"c_name_last\":\"Doe\""
        << ",\"c_addresses\":[{\"c_address_id\":1,\"c_address_kind\":\"home\","
          "\"c_street_1\":\"s1\",\"c_street_2\":\"s2\",\"c_city\":\"city\","
          "\"c_state\":\"ST\",\"c_zip\":\"12345\"}]"
        << ",\"c_phones\":[{\"c_phone_id\":1,\"c_phone_kind\":\"mobile\",\"c_phone_number\":\"555\"}]"
        << ",\"c_item_categories\":[{\"c_item_categorie_id\":1,\"c_item_categorie\":\"books\"}]"
        << ",\"c_extra_001\":\"e1\""
        << ",\"c_extra_002\":\"e2\""
        << ",\"c_extra_003\":\"e3\""
        << ",\"c_extra_016\":\"e16\""
        << ",\"c_orders\":[";
    for (int i = 0; i < n_orders; ++i) {
        if (i) oss << ",";
        oss << "{\"o_id\":" << (i + 1)
            << ",\"o_carrier_id\":2"
            << ",\"o_ol_cnt\":1"
            << ",\"o_all_local\":1"
            << ",\"o_entry_d\":\"2025-01-01\""
            << ",\"o_extra_001\":\"oe1\""
            << ",\"o_extra_016\":\"oe16\""
            << ",\"o_orderline\":[{\"ol_number\":1,\"ol_i_id\":10,\"ol_supply_w_id\":1,"
              "\"ol_quantity\":5,\"ol_amount\":99.9,\"ol_dist_info\":\"info\","
              "\"ol_delivery_d\":\"2025-01-02\"}]}";
    }
    oss << "]}";
    return oss.str();
}

static std::string make_payment(int64_t c_id) {
    std::ostringstream oss;
    oss << "{\"c_id\":" << c_id
        << ",\"c_balance\":-100.5"
        << ",\"c_ytd_payment\":100.5"
        << ",\"c_payment_cnt\":1}";
    return oss.str();
}

static std::string make_delivery(int64_t c_id, int64_t o_id) {
    std::ostringstream oss;
    oss << "{\"c_id\":" << c_id
        << ",\"c_balance\":4900.5"
        << ",\"c_orders\":[{\"o_id\":" << o_id
        << ",\"o_carrier_id\":5"
        << ",\"o_orderline\":[{\"ol_number\":1,\"ol_delivery_d\":\"2025-06-15 08:30:00\"}]}]}";
    return oss.str();
}

static std::string make_balance_update(int64_t c_id, double balance) {
    std::ostringstream oss;
    oss << "{\"c_id\":" << c_id << ",\"c_balance\":" << balance << "}";
    return oss.str();
}

static bool wait_for_compactions(DB& db, collection_id_t cid, int max_ms = 60000) {
    const auto start = std::chrono::steady_clock::now();
    while (db.GetPendingShardCount(cid) != 0 || !db.CompactionsIdle()) {
        if (std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count() > max_ms)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

// ---- 树结构读取辅助 ----
struct LeafInfo { bool found = false; bool is_null = false; std::string value; };

// 统计根节点下某 field_id 的 lca 元素个数
static size_t count_lca_elements(const DocumentEntry& e, field_type_t fid) {
    size_t cnt = 0;
    if (e.json_tree.empty()) return 0;
    for (uint16_t c : e.json_tree[0]) {
        if (c < e.json_field_pool.size() && e.json_field_pool[c].field_type_index == fid) cnt++;
    }
    return cnt;
}

// 获取根节点下某 field_id 的所有 lca 元素 pk
static std::vector<uint32_t> get_lca_pks(const DocumentEntry& e, field_type_t fid) {
    std::vector<uint32_t> pks;
    if (e.json_tree.empty()) return pks;
    for (uint16_t c : e.json_tree[0]) {
        if (c >= e.json_field_pool.size()) continue;
        if (e.json_field_pool[c].field_type_index == fid) pks.push_back(e.json_field_pool[c].begin);
    }
    return pks;
}

// 在根节点下按 (field_id, pk) 查找 lca 元素，返回其 pool 索引
static size_t find_lca_element(const DocumentEntry& e, field_type_t fid, uint32_t pk) {
    if (e.json_tree.empty()) return SIZE_MAX;
    for (uint16_t c : e.json_tree[0]) {
        if (c >= e.json_field_pool.size()) continue;
        if (e.json_field_pool[c].field_type_index != fid) continue;
        if (e.json_field_pool[c].begin == pk) return c;
    }
    return SIZE_MAX;
}

// 读取顶层叶子（根的直接叶子子节点）的值/null 状态
static LeafInfo get_toplevel_leaf(const DocumentEntry& e, field_type_t fid) {
    LeafInfo info;
    if (e.json_tree.empty()) return info;
    for (uint16_t c : e.json_tree[0]) {
        if (c >= e.json_field_pool.size()) continue;
        if (e.json_field_pool[c].field_type_index != fid) continue;
        if (c < e.json_tree.size() && !e.json_tree[c].empty()) continue; // 跳过非叶子
        info.found = true;
        if (e.json_field_pool[c].end == NULL_END) info.is_null = true;
        else info.value = e.read_leaf_value(e.json_field_pool[c]);
        return info;
    }
    return info;
}

// 读取某 lca 节点下指定 field_id 的叶子值/null 状态
static LeafInfo get_leaf_under(const DocumentEntry& e, size_t lca_idx, field_type_t fid) {
    LeafInfo info;
    if (lca_idx >= e.json_tree.size()) return info;
    for (uint16_t c : e.json_tree[lca_idx]) {
        if (c >= e.json_field_pool.size()) continue;
        if (e.json_field_pool[c].field_type_index != fid) continue;
        if (c < e.json_tree.size() && !e.json_tree[c].empty()) continue; // 跳过非叶子
        info.found = true;
        if (e.json_field_pool[c].end == NULL_END) info.is_null = true;
        else info.value = e.read_leaf_value(e.json_field_pool[c]);
        return info;
    }
    return info;
}

int main() {
    std::string storage_dir = "./output/test_merge_update_db";
    system(("rm -rf " + storage_dir + " 2>/dev/null").c_str());

    auto options = std::make_shared<Options>();
    options->STORAGE_DIR = storage_dir;
    options->MEMTABLE_SIZE = 128 * 1024 * 1024;
    options->MEM_TABLE_MAX_SIZE = options->MEMTABLE_SIZE;
    // Keep switched shards pending so repeated updates deterministically
    // exercise newest-to-oldest lookup across multiple immutable shards.
    options->NUM_OF_COMPACTION_THREAD = 0;

    int ret = 0;
    {
        DB db(options);
        auto schema = create_customer_orders_schema();
        collection_id_t cid = db.AddCollection("customer_orders", schema);
        auto collection = db.GetCollectionByCollectionId(cid);

        // ---------- Phase 1: 插入完整文档（c_orders 有 2 个元素）----------
        doc_id_t doc_id = 0;
        {
            auto txn = db.BeginTransaction();
            doc_id = txn.AddDocument(cid, make_full_customer(1, 2));
            TCHECK(doc_id != 0 && doc_id != MAXDOCID, "insert returned valid doc_id");
        }
        // 等待写事务可见
        {
            auto rtxn = db.BeginReadOnlyTransaction();
            (void)rtxn;
        }
        {
            auto baseline = collection->get_document_entry(doc_id, MAXTIME);
            auto disc = baseline ? get_toplevel_leaf(*baseline, F_C_DISCOUNT) : LeafInfo{};
            auto ex2 = baseline ? get_toplevel_leaf(*baseline, F_C_EXTRA_02) : LeafInfo{};
            TCHECK(disc.found && !disc.is_null && disc.value == "0.1",
                  "baseline: c_discount == 0.1");
            TCHECK(ex2.found && !ex2.is_null && ex2.value == "e2",
                  "baseline: c_extra_002 == e2");
        }
        db.Memtable->switch_active_shard(collection);

        // ---------- Phase 2: PAYMENT 局部更新（只改 c_balance 等，不触及 c_orders）----------
        {
            auto txn = db.BeginTransaction();
            txn.UpdateDocument(cid, make_payment(1));
        }

        // 读取合并后的最新内存版本
        auto entry_after_payment = collection->get_document_entry(doc_id, MAXTIME);
        TCHECK(entry_after_payment != nullptr, "after PAYMENT: entry exists in memory");

        if (entry_after_payment) {
            const auto& e = *entry_after_payment;

            // c_orders lca 结构应保留：仍是 2 个元素，pk = [0, 1]
            size_t n_orders = count_lca_elements(e, F_C_ORDERS);
            TCHECK(n_orders == 2, "after PAYMENT: c_orders still has 2 elements (lca preserved)");

            auto pks = get_lca_pks(e, F_C_ORDERS);
            TCHECK(pks.size() == 2 && pks[0] == 0 && pks[1] == 1,
                  "after PAYMENT: c_orders pks == [0,1]");

            // 被更新叶子 c_balance = 新值 -100.5
            auto bal = get_toplevel_leaf(e, F_C_BALANCE);
            TCHECK(bal.found && !bal.is_null && bal.value == "-100.5",
                  "after PAYMENT: c_balance == -100.5 (updated value)");

            // 被更新叶子 c_payment_cnt = 1
            auto pcnt = get_toplevel_leaf(e, F_C_PAYCNT);
            TCHECK(pcnt.found && !pcnt.is_null && pcnt.value == "1",
                  "after PAYMENT: c_payment_cnt == 1 (updated value)");

            // 未更新顶层叶子也必须保留旧值，不能依赖查询阶段跨层补值。
            auto disc = get_toplevel_leaf(e, F_C_DISCOUNT);
            TCHECK(disc.found && !disc.is_null && disc.value == "0.1",
                  "after PAYMENT: c_discount == 0.1 (untouched value preserved)");

            // 未更新顶层字符串叶子同样保留旧值。
            auto ex2 = get_toplevel_leaf(e, F_C_EXTRA_02);
            TCHECK(ex2.found && !ex2.is_null && ex2.value == "e2",
                  "after PAYMENT: c_extra_002 == e2 (untouched value preserved)");

            // update 未触及 c_orders，完整新版本必须保留旧元素及其叶子值。
            size_t ord0 = find_lca_element(e, F_C_ORDERS, 0);
            TCHECK(ord0 != SIZE_MAX, "after PAYMENT: c_orders[pk=0] element exists");
            if (ord0 != SIZE_MAX) {
                auto oid = get_leaf_under(e, ord0, F_O_ID);
                TCHECK(oid.found && !oid.is_null && oid.value == "1",
                      "after PAYMENT: c_orders[0].o_id == 1 (untouched value preserved)");
            }
        }
        db.Memtable->switch_active_shard(collection);

        // ---------- Phase 3: DELIVERY 局部更新（新增 c_orders 元素 o_id=3）----------
        {
            auto txn = db.BeginTransaction();
            txn.UpdateDocument(cid, make_delivery(1, 3));
        }

        auto entry_after_delivery = collection->get_document_entry(doc_id, MAXTIME);
        TCHECK(entry_after_delivery != nullptr, "after DELIVERY: entry exists in memory");

        if (entry_after_delivery) {
            const auto& e = *entry_after_delivery;

            // c_orders lca = 旧 [0,1] ∪ 新 [2] => [0,1,2]（3 个元素）
            size_t n_orders = count_lca_elements(e, F_C_ORDERS);
            TCHECK(n_orders == 3, "after DELIVERY: c_orders has 3 elements (lca union)");

            auto pks = get_lca_pks(e, F_C_ORDERS);
            bool pks_ok = (pks.size() == 3);
            if (pks_ok) {
                std::vector<uint32_t> expected = {0, 1, 2};
                for (size_t i = 0; i < 3; ++i) {
                    if (pks[i] != expected[i]) { pks_ok = false; break; }
                }
            }
            TCHECK(pks_ok, "after DELIVERY: c_orders pks == [0,1,2] (union of old+new)");

            // c_balance = DELIVERY 的新值 4900.5（覆盖 PAYMENT 的值）
            auto bal = get_toplevel_leaf(e, F_C_BALANCE);
            TCHECK(bal.found && !bal.is_null && bal.value == "4900.5",
                  "after DELIVERY: c_balance == 4900.5 (latest update value)");

            // 新元素 c_orders[2] 的 o_id = 3（来自 update）
            size_t ord2 = find_lca_element(e, F_C_ORDERS, 2);
            TCHECK(ord2 != SIZE_MAX, "after DELIVERY: c_orders[pk=2] (new element) exists");
            if (ord2 != SIZE_MAX) {
                auto oid = get_leaf_under(e, ord2, F_O_ID);
                TCHECK(oid.found && !oid.is_null && oid.value == "3",
                      "after DELIVERY: c_orders[2].o_id == 3 (from update)");

                auto ocarrier = get_leaf_under(e, ord2, F_O_CARRIER);
                TCHECK(ocarrier.found && !ocarrier.is_null && ocarrier.value == "5",
                      "after DELIVERY: c_orders[2].o_carrier_id == 5 (from update)");

                // o_ol_cnt 未在 update 中出现 => null
                auto olcnt = get_leaf_under(e, ord2, F_O_OL_CNT);
                TCHECK(olcnt.found && olcnt.is_null,
                      "after DELIVERY: c_orders[2].o_ol_cnt is null (missing in update, schema-null)");

                // o_orderline 子数组存在（来自 update）
                size_t ol_elem = SIZE_MAX;
                for (uint16_t c : e.json_tree[ord2]) {
                    if (c < e.json_field_pool.size() &&
                        e.json_field_pool[c].field_type_index == F_O_ORDERLINE) {
                        ol_elem = c; break;
                    }
                }
                TCHECK(ol_elem != SIZE_MAX, "after DELIVERY: c_orders[2].o_orderline exists");
                if (ol_elem != SIZE_MAX) {
                    auto olnum = get_leaf_under(e, ol_elem, F_OL_NUMBER);
                    TCHECK(olnum.found && !olnum.is_null && olnum.value == "1",
                          "after DELIVERY: c_orders[2].o_orderline[0].ol_number == 1");
                }
            }

            // 旧元素 c_orders[0] 未被本次 update 触及，结构和值均应继续保留。
            size_t ord0 = find_lca_element(e, F_C_ORDERS, 0);
            TCHECK(ord0 != SIZE_MAX, "after DELIVERY: old c_orders[pk=0] still exists");
            if (ord0 != SIZE_MAX) {
                auto oid = get_leaf_under(e, ord0, F_O_ID);
                TCHECK(oid.found && !oid.is_null && oid.value == "1",
                      "after DELIVERY: c_orders[0].o_id == 1 (old value preserved)");
            }
        }

        // Q22 has customer-level predicates but COUNT(c_orders) and
        // SUM(c_balance) at different cardinalities. The count must reflect
        // all three orders while the balance contributes exactly once.
        {
            auto txn = db.BeginReadOnlyTransaction();
            HierarchicalAggregatePlan plan;
            plan.granularity_field_id = ROOT_GRANULARITY;
            HierarchicalPredicate phone;
            phone.field_id = F_C_PHONE;
            phone.any_prefix = {"5"};
            plan.predicates = {
                {F_C_BALANCE, ValueFilterType::GREATER_THAN, 0.0, {}},
                {F_C_STATE, ValueFilterType::PREFIX, std::string("S"), {}},
                phone,
            };
            plan.aggregates = {
                {F_C_ORDERS, GroupAggregateOp::COUNT},
                {F_C_BALANCE, GroupAggregateOp::SUM},
            };
            auto result = txn.ExecuteBitmapChain(cid, plan);
            double order_count = 0.0, balance_sum = 0.0;
            for (const auto& [key, bucket] : result.groups) {
                (void)key;
                if (bucket.values.size() >= 2) {
                    order_count += bucket.values[0];
                    balance_sum += bucket.values[1];
                }
            }
            TCHECK(order_count == 3.0,
                   "Q22 mixed-cardinality aggregate counts c_orders occurrences");
            TCHECK(balance_sum == 4900.5,
                   "Q22 mixed-cardinality aggregate sums c_balance once per customer");
        }
        db.Memtable->switch_active_shard(collection);

        // ---------- Phase 4: another scalar update in a third shard ----------
        // The newest old version is the DELIVERY shard, not the baseline or
        // first PAYMENT shard. Its appended order must survive this update.
        {
            auto txn = db.BeginTransaction();
            txn.UpdateDocument(cid, make_payment(1));
        }
        auto entry_after_second_payment = collection->get_document_entry(doc_id, MAXTIME);
        TCHECK(entry_after_second_payment != nullptr,
               "after second PAYMENT: entry exists in newest active shard");
        if (entry_after_second_payment) {
            const auto& e = *entry_after_second_payment;
            TCHECK(count_lca_elements(e, F_C_ORDERS) == 3,
                   "after second PAYMENT: DELIVERY-appended order survives across pending shards");
            auto bal = get_toplevel_leaf(e, F_C_BALANCE);
            TCHECK(bal.found && !bal.is_null && bal.value == "-100.5",
                   "after second PAYMENT: newest scalar value is visible");
        }
    } // db 析构

    // Regression for batch SSTable tree-cursor alignment: keep three physical
    // documents in one file, replace the middle document in memory, and make
    // sure the later disk document is not decoded with the skipped document's
    // tree payload.  The expected result is derived from point reads.
    const std::string cursor_dir = storage_dir + "_cursor";
    system(("rm -rf " + cursor_dir + " 2>/dev/null").c_str());
    {
        auto cursor_options = std::make_shared<Options>();
        cursor_options->STORAGE_DIR = cursor_dir;
        cursor_options->NUM_OF_COMPACTION_THREAD = 1;
        DB db(cursor_options);
        auto schema = create_customer_orders_schema();
        collection_id_t cid = db.AddCollection("customer_orders", schema);
        auto collection = db.GetCollectionByCollectionId(cid);

        std::vector<doc_id_t> ids;
        {
            auto txn = db.BeginTransaction();
            for (int c = 1; c <= 3; ++c)
                ids.push_back(txn.AddDocument(cid, make_full_customer(c, 2)));
        }
        db.Memtable->switch_active_shard(collection);
        TCHECK(wait_for_compactions(db, cid),
               "cursor regression: baseline documents flushed to one SSTable");

        // Update only the middle document.  Its complete merged tree remains
        // in the active shard while the old disk version is intentionally
        // shadowed during the aggregate's physical scan.
        {
            auto txn = db.BeginTransaction();
            txn.UpdateDocument(cid, make_payment(2));
        }

        auto point = db.BeginReadOnlyTransaction();
        double expected_count = 0.0;
        double expected_sum = 0.0;
        for (size_t i = 0; i < ids.size(); ++i) {
            auto entry = point.GetDocument(collection.get(), ids[i], MAXTIME);
            TCHECK(entry != nullptr,
                   "cursor regression: point-read oracle document exists");
            if (!entry) continue;
            expected_count += static_cast<double>(count_lca_elements(*entry, F_C_ORDERS));
            auto balance = get_toplevel_leaf(*entry, F_C_BALANCE);
            if (balance.found && !balance.is_null) expected_sum += std::stod(balance.value);
        }

        HierarchicalAggregatePlan plan;
        plan.granularity_field_id = ROOT_GRANULARITY;
        plan.keys = {{F_C_ID, 0}};
        plan.aggregates = {
            {F_C_ORDERS, GroupAggregateOp::COUNT},
            {F_C_BALANCE, GroupAggregateOp::SUM},
        };
        auto result = point.HierarchicalAggregate(cid, plan);
        double actual_count = 0.0;
        double actual_sum = 0.0;
        bool per_key_ok = result.groups.size() == ids.size();
        for (int64_t c = 1; c <= 3; ++c) {
            auto it = result.groups.find(HierarchicalGroupKey{c});
            if (it == result.groups.end() || it->second.values.size() < 2) {
                per_key_ok = false;
                continue;
            }
            actual_count += it->second.values[0];
            actual_sum += it->second.values[1];
        }
        TCHECK(per_key_ok && actual_count == expected_count &&
                   std::fabs(actual_sum - expected_sum) < 1e-9,
               "cursor regression: batch aggregate equals point-read oracle after middle-version shadow");
    }
    system(("rm -rf " + cursor_dir + " 2>/dev/null").c_str());

    // Exercise the real background path: several flush workers, repeated
    // versions of the same doc_id, and forced L0->L1 compaction. The point-read
    // oracle and hierarchy scan must observe exactly the same latest versions.
    const std::string compaction_dir = storage_dir + "_compaction";
    system(("rm -rf " + compaction_dir + " 2>/dev/null").c_str());
    {
        auto concurrent_options = std::make_shared<Options>();
        concurrent_options->STORAGE_DIR = compaction_dir;
        concurrent_options->NUM_OF_COMPACTION_THREAD = 4;
        concurrent_options->LEVEL_BASE_SSTABLE_COUNT = 1;
        concurrent_options->MAX_COMPACTION_FILES = 2;
        DB db(concurrent_options);
        auto schema = create_customer_orders_schema();
        collection_id_t cid = db.AddCollection("customer_orders", schema);
        auto collection = db.GetCollectionByCollectionId(cid);

        constexpr int kDocs = 8;
        std::vector<doc_id_t> doc_ids(kDocs);
        std::vector<double> expected_balance(kDocs, 5000.0);
        for (int i = 0; i < kDocs; ++i) {
            auto txn = db.BeginTransaction();
            doc_ids[i] = txn.AddDocument(cid, make_full_customer(100 + i, 2));
            db.Memtable->switch_active_shard(collection);
        }
        TCHECK(wait_for_compactions(db, cid),
               "concurrent compaction: baseline flushes become idle");

        for (int seq = 0; seq < 64; ++seq) {
            const int i = seq % kDocs;
            expected_balance[i] = 6000.0 + seq;
            auto txn = db.BeginTransaction();
            txn.UpdateDocument(cid, make_balance_update(100 + i, expected_balance[i]));
            db.Memtable->switch_active_shard(collection);
        }
        TCHECK(wait_for_compactions(db, cid),
               "concurrent compaction: repeated update flushes become idle");

        bool points_ok = true;
        double oracle_sum = 0.0;
        {
            auto txn = db.BeginReadOnlyTransaction();
            for (int i = 0; i < kDocs; ++i) {
                auto entry = txn.GetDocument(collection.get(), doc_ids[i], MAXTIME);
                auto balance = entry ? get_toplevel_leaf(*entry, F_C_BALANCE) : LeafInfo{};
                if (!balance.found || balance.is_null ||
                    std::fabs(std::stod(balance.value) - expected_balance[i]) > 1e-9 ||
                    count_lca_elements(*entry, F_C_ORDERS) != 2) {
                    points_ok = false;
                    break;
                }
                oracle_sum += expected_balance[i];
            }
        }
        TCHECK(points_ok,
               "concurrent compaction: point reads retain every latest balance and order array");

        bool unique_files = true;
        bool leveled_ranges = true;
        Version* version = db.GetCurrentVersion();
        if (version && cid < version->FileIndex.size()) {
            for (size_t level = 0; level < version->FileIndex[cid].size(); ++level) {
                doc_id_t previous_end = 0;
                doc_id_t previous_begin = 0;
                std::string previous_file;
                bool have_previous = false;
                std::unordered_set<doc_id_t> level_ids;
                for (auto* file : version->FileIndex[cid][level]) {
                    if (level > 0 && have_previous && file->doc_id_b <= previous_end) {
                        leveled_ranges = false;
                        std::cerr << "  [range-overlap] level=" << level
                                  << " previous=" << previous_file
                                  << " range=[" << previous_begin << ',' << previous_end << "]"
                                  << " current=" << file->file_name
                                  << " range=[" << file->doc_id_b << ',' << file->doc_id_e
                                  << "]\n";
                    }
                    previous_end = file->doc_id_e;
                    previous_begin = file->doc_id_b;
                    previous_file = file->file_name;
                    have_previous = true;
                    std::unordered_set<doc_id_t> ids;
                    DocumentSSTableParser parser(
                        db.ReaderCaches->find(file), db.options, collection->schema);
                    while (parser.getNextDocMsg()) {
                        const auto did = parser.getNowDocId();
                        if (!ids.insert(did).second) unique_files = false;
                        if (level > 0 && !level_ids.insert(did).second) {
                            leveled_ranges = false;
                            std::cerr << "  [duplicate-level-doc] level=" << level
                                      << " file=" << file->file_name << " doc_id=" << did << "\n";
                        }
                    }
                }
            }
        }
        TCHECK(unique_files,
               "concurrent compaction: no SSTable contains duplicate doc_ids");
        TCHECK(leveled_ranges,
               "concurrent compaction: receiving levels retain non-overlapping ranges");

        auto txn = db.BeginReadOnlyTransaction();
        HierarchicalAggregatePlan plan;
        plan.granularity_field_id = ROOT_GRANULARITY;
        HierarchicalPredicate phone;
        phone.field_id = F_C_PHONE;
        phone.any_prefix = {"5"};
        plan.predicates = {
            {F_C_BALANCE, ValueFilterType::GREATER_THAN, 0.0, {}},
            {F_C_STATE, ValueFilterType::PREFIX, std::string("S"), {}},
            phone,
        };
        plan.aggregates = {
            {F_C_ORDERS, GroupAggregateOp::COUNT},
            {F_C_BALANCE, GroupAggregateOp::SUM},
        };
        auto result = txn.ExecuteBitmapChain(cid, plan);
        double hierarchy_count = 0.0, hierarchy_sum = 0.0;
        for (const auto& [key, bucket] : result.groups) {
            (void)key;
            if (bucket.values.size() >= 2) {
                hierarchy_count += bucket.values[0];
                hierarchy_sum += bucket.values[1];
            }
        }
        TCHECK(hierarchy_count == kDocs * 2,
               "concurrent compaction: Q22 hierarchy count equals point-read oracle");
        if (std::fabs(hierarchy_sum - oracle_sum) >= 1e-6)
            std::cerr << "  [hierarchy-mismatch] expected_sum=" << oracle_sum
                      << " actual_sum=" << hierarchy_sum << "\n";
        TCHECK(std::fabs(hierarchy_sum - oracle_sum) < 1e-6,
               "concurrent compaction: Q22 hierarchy sum equals point-read oracle");
    }
    system(("rm -rf " + compaction_dir + " 2>/dev/null").c_str());

    system(("rm -rf " + storage_dir + " 2>/dev/null").c_str());

    std::cout << "\n==== test_merge_update summary: "
              << g_passed << " passed, " << g_failed << " failed ====" << std::endl;
    ret = (g_failed == 0) ? 0 : 1;
    return ret;
}
