/**
 * test_disk_pipeline.cpp — 隔离验证磁盘侧 filter 流水线 (from_x_to_lca + from_lca_to_y)
 *
 * 目的: 排除内存 / sync 的干扰, 用极小的已知数据集直接验证单个 SSTable 上的
 *       x->lca->y bitmap 流水线 + 右对齐 MSB 优先解码是否正确。
 *
 * 场景: 5 个 doc, 每 doc 恰好 1 个 c_orders, o_id = {10,20,30,40,50},
 *       o_ol_cnt = {101,202,303,404,505}, 单次 flush 成 1 个 sstable。
 *       对属性 x=o_id 施加若干过滤条件, 期望 bitmap_y 中被选中的位 = 满足条件的 doc。
 */

#include "BLEND/db/DB.h"
#include "BLEND/db/Transaction.h"
#include "BLEND/memory/DocumentCollectionManager.h"
#include "BLEND/utils/Options.h"
#include "BLEND/utils/types.h"
#include "BLEND/sstable/Version.h"
#include "BLEND/sstable/DocumentSSTableParser.h"
#include "BLEND/file/FileReader.h"
#include "BLEND/file/FileReaderCache.h"

#include <algorithm>
#include <iostream>
#include <string>
#include <vector>
#include <sstream>
#include <thread>
#include <chrono>
#include <bitset>
#include <cstdint>
#include <unistd.h>

using namespace BLEND;
using namespace std::chrono;

#include "tools/generated_customer_orders_schema.h"

static constexpr field_type_t FIELD_X   = 45; // o_id
static constexpr field_type_t FIELD_Y   = 47; // o_ol_cnt
static constexpr field_type_t FIELD_LCA = 44; // c_orders
static constexpr field_type_t FIELD_C_ID = 0;
static constexpr field_type_t FIELD_ORDERLINE = 66;
static constexpr field_type_t FIELD_OL_NUMBER = 67;
static constexpr field_type_t FIELD_OL_AMOUNT = 71;
static constexpr field_type_t FIELD_OL_DELIVERY_D = 73;

static int g_passed = 0, g_failed = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { std::cerr << "  [FAIL] " << msg << std::endl; g_failed++; } \
    else { std::cout << "  [PASS] " << msg << std::endl; g_passed++; } \
} while(0)

// 右对齐 MSB 优先: n 有效位, 前 zero_off 位为填充 0, occurrence i 位于全局 MSB 序号 zero_off+i
static inline int get_bit(const std::vector<uint64_t>& bm, size_t n, size_t i) {
    size_t zero_off = (64 - (n % 64)) % 64;
    size_t idx = zero_off + i;
    size_t g = idx / 64, b = 63 - (idx % 64);
    if (g >= bm.size()) return -1;
    return (int)((bm[g] >> b) & 1ULL);
}
static inline std::vector<uint64_t> make_all_ones_bitmap(size_t n) {
    std::vector<uint64_t> bm((n + 63) / 64, 0);
    size_t zero_off = (64 - (n % 64)) % 64;
    for (size_t i = 0; i < n; i++) {
        size_t idx = zero_off + i;
        bm[idx / 64] |= (1ULL << (63 - (idx % 64)));
    }
    return bm;
}
static void dump_bm(const char* label, const std::vector<uint64_t>& bm) {
    std::cerr << "      " << label << " [" << bm.size() << "]: ";
    for (auto v : bm) std::cerr << std::bitset<64>(v) << " ";
    std::cerr << std::endl;
}

static void wait_for_flush(DB& db, collection_id_t cid, int max_ms = 30000) {
    auto start = steady_clock::now();
    while (true) {
        Version* ver = db.GetCurrentVersion();
        int pend = 0;
        if (ver) for (auto& ps : ver->GetPendingShards()) if (ps.collection_id == cid) pend++;
        if (pend == 0) break;
        if (duration_cast<milliseconds>(steady_clock::now() - start).count() > max_ms) break;
        std::this_thread::sleep_for(milliseconds(50));
    }
    std::this_thread::sleep_for(milliseconds(300));
}

static std::string make_doc(int c_id, int64_t o_id, int64_t o_ol_cnt) {
    const std::string delivery = "delivery-" + std::to_string(o_id) + "-" + std::string(48, 'x');
    std::ostringstream oss;
    oss << "{\"c_id\":" << c_id
        << ",\"c_orders\":[{\"o_id\":" << o_id
	        << ",\"o_ol_cnt\":" << o_ol_cnt
	        << ",\"o_orderline\":[{\"ol_number\":1,\"ol_amount\":" << o_id << ".5"
	        << ",\"ol_delivery_d\":\"" << delivery << "\"}]}]}";
    return oss.str();
}

int main() {
    std::string storage_dir = "./output/test_disk_pipeline_db";
    system(("rm -rf " + storage_dir + " 2>/dev/null").c_str());

    std::cout << "=== disk pipeline isolated test (x=o_id y=o_ol_cnt lca=c_orders) ===" << std::endl;

    auto options = std::make_shared<Options>();
    options->STORAGE_DIR = storage_dir;
    options->NUM_OF_COMPACTION_THREAD = 2;
    // Force fixed-length columns to span several read buffers so random
    // position reads exercise both forward scans and backward re-reads.
    options->READ_BUFFER_SIZE = 32;

    std::vector<int64_t> oids = {10, 20, 30, 40, 50};
    std::vector<int64_t> ocnt = {101, 202, 303, 404, 505};

    {
        DB db(options);
        auto schema = create_customer_orders_schema();
        collection_id_t cid = db.AddCollection("customer_orders", schema);
        auto collection = db.GetCollectionByCollectionId(cid);
        auto schema_ptr = collection->schema;

        std::vector<doc_id_t> dids;
        {
            auto txn = db.BeginTransaction();
            for (size_t i = 0; i < oids.size(); i++) {
                doc_id_t d = txn.AddDocument(cid, make_doc((int)i + 1, oids[i], ocnt[i]));
                dids.push_back(d);
                std::cout << "  insert c_id=" << i + 1 << " o_id=" << oids[i]
                          << " o_ol_cnt=" << ocnt[i] << " -> doc_id=" << d << std::endl;
            }
        }
        db.Memtable->switch_active_shard(collection);
        wait_for_flush(db, cid);

        {
            auto txn = db.BeginTransaction();
            auto grouped = txn.GroupByAggregate<int64_t>(
                cid, FIELD_X, FIELD_Y,
                ValueFilter<int64_t>{ValueFilterType::GREATER_THAN, 25},
                FIELD_Y,
                {{FIELD_X, GroupAggregateOp::SUM}, {FIELD_Y, GroupAggregateOp::COUNT}});
            bool aggregate_ok = grouped.groups.size() == 3;
            for (size_t i = 2; i < oids.size() && aggregate_ok; ++i) {
                auto it = grouped.groups.find(GroupAggregateKey{ocnt[i]});
                aggregate_ok = it != grouped.groups.end() && it->second.count == 1 &&
                    it->second.values.size() == 2 && it->second.values[0] == static_cast<double>(oids[i]) &&
                    it->second.values[1] == 1.0;
            }
            CHECK(aggregate_ok, "GroupByAggregate disk SUM/COUNT");

	        HierarchicalAggregatePlan document_plan;
	        document_plan.granularity_field_id = ROOT_GRANULARITY;
	        document_plan.keys = {{FIELD_C_ID, 0}};
	        document_plan.aggregates = {{FIELD_OL_AMOUNT, GroupAggregateOp::SUM}};
	        auto by_document = txn.HierarchicalAggregate(cid, document_plan);
	        CHECK(by_document.groups.size() == 5 && !by_document.used_mvcc_fallback,
	              "HierarchicalAggregate document granularity clean-disk pass");

	        HierarchicalAggregatePlan order_plan;
	        order_plan.granularity_field_id = FIELD_LCA;
	        order_plan.keys = {{FIELD_C_ID, 0}, {FIELD_X, 0}};
	        order_plan.aggregates = {{FIELD_OL_AMOUNT, GroupAggregateOp::SUM}};
	        order_plan.having = HierarchicalHaving{0, ValueFilterType::GREATER_THAN, 30.0};
	        auto by_order = txn.HierarchicalAggregate(cid, order_plan);
	        CHECK(by_order.groups.size() == 3,
	              "HierarchicalAggregate compound ancestor key and HAVING");

	        HierarchicalAggregatePlan line_plan;
	        line_plan.granularity_field_id = FIELD_ORDERLINE;
	        line_plan.keys = {{FIELD_C_ID, 0}, {FIELD_X, 0}, {FIELD_OL_NUMBER, 0}};
	        line_plan.aggregates = {{FIELD_OL_AMOUNT, GroupAggregateOp::SUM},
	                                {0, GroupAggregateOp::COUNT}};
	        auto by_line = txn.HierarchicalAggregate(cid, line_plan);
	        bool line_ok = by_line.groups.size() == 5;
	        for (const auto& [key, bucket] : by_line.groups)
	            line_ok = line_ok && key.size() == 3 && bucket.values.size() == 2 &&
	                      bucket.values[1] == 1.0;
	        CHECK(line_ok, "HierarchicalAggregate orderline granularity with ancestor propagation");
        }

        Version* ver = db.GetCurrentVersion();
        FileMetaData* f = nullptr;
        for (size_t lv = 0; ver && cid < ver->FileIndex.size() && lv < ver->FileIndex[cid].size(); lv++)
            for (auto* ff : ver->FileIndex[cid][lv]) if (ff) { f = ff; break; }
        if (!f) { std::cerr << "no sstable file!" << std::endl; return 2; }

        FileReader* rd = db.ReaderCaches->find(f);
        FileReaderRef rref(rd);
        DocumentSSTableParser probe(rd, db.options, schema_ptr);
        uint32_t cx = probe.getFieldTypeCount(FIELD_X);
        uint32_t inx = probe.getFieldTypeIncludeNullCount(FIELD_X);
        uint32_t cy = probe.getFieldTypeCount(FIELD_Y);
        uint32_t iny = probe.getFieldTypeIncludeNullCount(FIELD_Y);
        std::cout << "  field_type_count(x=o_id)=" << cx << " include_null=" << inx << std::endl;
        std::cout << "  field_type_count(y=o_ol_cnt)=" << cy << " include_null=" << iny << std::endl;

        {
            rd->AddRef();
            DocumentSSTableParser random_read(rd, db.options, schema_ptr);
            bool forward_ok = true;
            for (size_t i = 0; i < oids.size(); ++i) {
                auto value = random_read.getSpecialPositionFieldValue<double>(FIELD_OL_AMOUNT, i, MAXTIME);
                forward_ok = forward_ok && value.first && value.second == static_cast<double>(oids[i]) + 0.5;
            }
            auto rewind = random_read.getSpecialPositionFieldValue<double>(FIELD_OL_AMOUNT, 0, MAXTIME);
            CHECK(forward_ok && rewind.first && rewind.second == static_cast<double>(oids[0]) + 0.5,
                  "random fixed-column read can rewind across buffer boundary");
        }

        {
            rd->AddRef();
            DocumentSSTableParser random_read(rd, db.options, schema_ptr);
            bool forward_ok = true;
            for (size_t i = 0; i < oids.size(); ++i) {
                const std::string expected = "delivery-" + std::to_string(oids[i]) + "-" + std::string(48, 'x');
                auto value = random_read.getSpecialPositionFieldValue<std::string>(
                    FIELD_OL_DELIVERY_D, i, MAXTIME);
                forward_ok = forward_ok && value.first && value.second == expected;
            }
            const std::string expected = "delivery-" + std::to_string(oids[0]) + "-" + std::string(48, 'x');
            auto rewind = random_read.getSpecialPositionFieldValue<std::string>(
                FIELD_OL_DELIVERY_D, 0, MAXTIME);
            CHECK(forward_ok && rewind.first && rewind.second == expected,
                  "random variable-column read can rewind across offset and data buffers");
        }

        // 顺序遍历 doc, 记录 doc 顺序 + 每 doc y 出现数（用于解码对齐）
        std::vector<doc_id_t> doc_order;
        {
            rd->AddRef();
            DocumentSSTableParser tmp(rd, db.options, schema_ptr);
            while (tmp.getNextDocMsg()) {
                tmp.getNextDocTreeStructure();
                doc_order.push_back(tmp.getNowDocId());
            }
        }
        std::cout << "  doc order in sstable:";
        for (auto d : doc_order) std::cout << " " << d;
        std::cout << std::endl;

        struct Case { ValueFilterType t; int64_t k; const char* name; std::vector<int> expect_pos; };
        std::vector<Case> cases = {
            { ValueFilterType::GREATER_THAN,          25,  "o_id>25",  {2,3,4} },
            { ValueFilterType::GREATER_THAN,          0,   "o_id>0",   {0,1,2,3,4} },
            { ValueFilterType::GREATER_THAN,          100, "o_id>100", {} },
            { ValueFilterType::EQUAL,                 30,  "o_id==30", {2} },
            { ValueFilterType::LESS_THAN,             25,  "o_id<25",  {0,1} },
            { ValueFilterType::LESS_THAN,             0,   "o_id<0",   {} },
        };

        for (auto& c : cases) {
            // 每个 case 用独立 parser（filter 会修改内部/输入 bitmap）
            rd->AddRef();
            DocumentSSTableParser p(rd, db.options, schema_ptr);
            ValueFilter<int64_t> filter{c.t, c.k};
            std::vector<uint64_t> bitmap_x = make_all_ones_bitmap(cx);
            auto bitmap_lca = p.filter_columnar_data_by_bitmap_from_x_to_lca<int64_t>(
                FIELD_X, FIELD_LCA, bitmap_x, filter, 0);
            auto bitmap_y = p.filter_columnar_data_by_bitmap_from_lca_to_y(
                FIELD_LCA, FIELD_Y, bitmap_lca);

            std::cout << "\n  --- " << c.name << " ---" << std::endl;
            dump_bm("bitmap_lca", bitmap_lca);
            dump_bm("bitmap_y  ", bitmap_y);

            std::vector<int> got_pos;
            for (uint32_t i = 0; i < cy; i++)
                if (get_bit(bitmap_y, cy, i) == 1) got_pos.push_back((int)i);

            std::ostringstream gs, es;
            for (int p2 : got_pos) gs << p2 << ",";
            for (int p2 : c.expect_pos) es << p2 << ",";
            bool ok = (got_pos == c.expect_pos);
            CHECK(ok, std::string(c.name) + " selected pos got={" + gs.str() + "} exp={" + es.str() + "}");
        }

        auto old_snapshot = db.BeginReadOnlyTransaction();
        {
            auto writer = db.BeginTransaction();
            writer.UpdateDocument(cid, R"({"c_id":1,"c_orders":[{"o_id":10,"o_ol_cnt":901}]})");
        }
        auto matches = [&](Transaction& snapshot, int64_t count) {
            return snapshot.QueryDocuments<int64_t>(cid, FIELD_Y, FIELD_X,
                ValueFilter<int64_t>{ValueFilterType::EQUAL, count});
        };
        {
            auto fresh = db.BeginReadOnlyTransaction();
            CHECK(matches(fresh, 101).empty(), "fresh snapshot excludes superseded disk match");
            CHECK(matches(fresh, 901) == std::vector<doc_id_t>{dids[0]}, "fresh snapshot finds updated value");
            CHECK(matches(old_snapshot, 101) == std::vector<doc_id_t>{dids[0]} && matches(old_snapshot, 901).empty(),
                  "old snapshot still sees disk value during mixed reads");
            auto all = fresh.QueryDocuments<int64_t>(cid, FIELD_Y, FIELD_X,
                ValueFilter<int64_t>{ValueFilterType::GREATER_THAN, 0});
            CHECK(all == dids, "suppressing one disk document preserves adjacent matches");
        }
        db.Memtable->switch_active_shard(collection);
        wait_for_flush(db, cid);
        auto flushed = db.BeginReadOnlyTransaction();
        CHECK(matches(flushed, 101).empty() && matches(flushed, 901) == std::vector<doc_id_t>{dids[0]},
              "fresh snapshot keeps updated value after flush");
        CHECK(matches(old_snapshot, 101) == std::vector<doc_id_t>{dids[0]} && matches(old_snapshot, 901).empty(),
              "old snapshot keeps disk value after flush");
    }

    {
        options->STORAGE_DIR = storage_dir + "/split_boundary";
        options->LEVEL_BASE_SSTABLE_COUNT = 1;
        options->NUM_OF_COMPACTION_THREAD = 1;
        options->SSTABLE_SIZE_LIMIT = 1;
        DB db(options);
        auto cid = db.AddCollection("customer_orders", create_customer_orders_schema());
        auto collection = db.GetCollectionByCollectionId(cid);
        std::vector<doc_id_t> ids;
        for (int batch = 0; batch < 2; ++batch) {
            {
                auto txn = db.BeginTransaction();
                for (int i = 1; i <= 4; ++i) {
                    const int id = batch * 4 + i;
                    ids.push_back(txn.AddDocument(cid, make_doc(id, id, id * 10)));
                }
            }
            db.Memtable->switch_active_shard(collection);
            wait_for_flush(db, cid);
        }
        const auto deadline = steady_clock::now() + seconds(10);
        while (!db.CompactionsIdle() && steady_clock::now() < deadline)
            std::this_thread::sleep_for(milliseconds(10));
        if (db.CompactionsIdle()) {
            const auto& levels = db.GetCurrentVersion()->FileIndex.at(cid);
            CHECK(levels.size() > 1 && levels[1].size() > 1, "compaction splits into multiple L1 files");
            if (levels.size() > 1) {
                for (size_t i = 1; i < levels[1].size(); ++i)
                    CHECK(levels[1][i - 1]->doc_id_e < levels[1][i]->doc_id_b,
                          "adjacent L1 files have disjoint document ranges");
            }
            auto snapshot = db.BeginReadOnlyTransaction();
            for (auto id : ids)
                CHECK(snapshot.GetDocument(collection.get(), id) != nullptr,
                      "point lookup after compaction: doc_id=" << id);
            if (levels.size() > 1 && levels[1].size() > 1) {
                const auto boundary = levels[1].front()->doc_id_e;
                const auto it = std::find(ids.begin(), ids.end(), boundary);
                CHECK(it != ids.end(), "L1 split boundary belongs to an inserted document");
                if (it != ids.end()) {
                    const auto key = std::to_string(it - ids.begin() + 1);
                    {
                        auto writer = db.BeginTransaction();
                        writer.UpdateDocument(cid, "{\"c_id\":" + key + ",\"c_orders\":[{\"o_id\":" +
                                                       key + ",\"o_ol_cnt\":901}]}");
                    }
                    const ValueFilter<int64_t> updated{ValueFilterType::EQUAL, 901};
                    const auto matches = [&](Transaction& txn) {
                        return txn.QueryDocuments<int64_t>(cid, FIELD_Y, FIELD_X, updated);
                    };
                    const std::vector<doc_id_t> expected{boundary};
                    auto fresh = db.BeginReadOnlyTransaction();
                    CHECK(matches(fresh) == expected, "update reaches document at compaction split boundary");
                    CHECK(matches(snapshot).empty(), "old snapshot excludes split boundary update");
                    db.Memtable->switch_active_shard(collection);
                    wait_for_flush(db, cid);
                    auto flushed = db.BeginReadOnlyTransaction();
                    CHECK(matches(flushed) == expected, "split boundary update remains visible after flush");
                    CHECK(matches(snapshot).empty(), "old snapshot excludes split boundary update after flush");
                }
            }
        } else {
            CHECK(false, "compaction finished before split boundary checks");
        }
    }

    std::cout << "\n=== RESULTS: " << g_passed << " passed, " << g_failed << " failed ===" << std::endl;
    system(("rm -rf " + storage_dir + " 2>/dev/null").c_str());
    return g_failed ? 1 : 0;
}
