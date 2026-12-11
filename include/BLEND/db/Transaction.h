#pragma once

#include "DB.h"
#include "BLEND/db/UpdateTree.h"
#include "BLEND/db/StorageTreeView.h"
#include "BLEND/sstable/DocumentSSTableParser.h"
#include "BLEND/utils/types.h"
#include <vector>
#include <map>
#include <functional>
#include <limits>
#include <atomic>
#include <optional>
#include <string>
#include <unordered_set>
#include <variant>
#include <unordered_map>

namespace BLEND
{
	// Type alias for compatibility
	using Collection = DocumentCollection;

	// 查询路径统计：mask 快速路径 vs 慢速回退
	// （监测 n_docs_with_lca/y != doc_count 的慢速回退是否仍被触发）
	extern std::atomic<size_t> g_query_lca_fast;
	extern std::atomic<size_t> g_query_lca_fallback;
	extern std::atomic<size_t> g_query_y_fast;
	extern std::atomic<size_t> g_query_y_fallback;
	extern std::atomic<size_t> g_get_doc_fields_raw_calls;
	// Optional per-query stage profiler.  The pointer is thread-local so the
	// Phase A driver can profile one query without adding synchronization to the
	// normal query path or mixing samples from concurrent Phase B queriers.
	struct QueryStageProfile {
		std::map<std::string, std::vector<double>> samples_ms;
		std::map<std::string, std::vector<uint64_t>> counters;
		void add(const std::string& name, double ms) {
			samples_ms[name].push_back(ms);
		}
		void add_counter(const std::string& name, uint64_t value) {
			counters[name].push_back(value);
		}
	};
	extern thread_local QueryStageProfile* g_query_stage_profile;
	// 查询条件定义
	template<typename T>
	struct QueryCondition {
		field_type_t field_id;
		ValueFilter<T> filter;

		QueryCondition(field_type_t fid, ValueFilterType filter_type, T value)
			: field_id(fid), filter{filter_type, value} {}
	};

	using SyncCandidateSet = std::unordered_set<doc_id_t>;

	// A query must project every physical document, but only documents present
	// in at least two memory/SSTable sources need cross-source LCA synchronization.
	// Keep those file-local locations separate from DiskXYResult::doc_ids so the
	// synchronization fast path cannot accidentally remove single-version docs
	// from the normal X -> LCA -> Y pipeline.
	struct DiskSyncCandidates {
		std::shared_ptr<std::vector<std::pair<doc_id_t, size_t>>> doc_ids;
		std::shared_ptr<std::vector<std::pair<size_t, size_t>>> parser_ids;

		DiskSyncCandidates()
			: doc_ids(std::make_shared<std::vector<std::pair<doc_id_t, size_t>>>()),
			  parser_ids(std::make_shared<std::vector<std::pair<size_t, size_t>>>()) {}
		DiskSyncCandidates(
			std::shared_ptr<std::vector<std::pair<doc_id_t, size_t>>> doc_ids,
			std::shared_ptr<std::vector<std::pair<size_t, size_t>>> parser_ids)
			: doc_ids(std::move(doc_ids)), parser_ids(std::move(parser_ids)) {}
	};

	// 磁盘层在lca的查询结果，每层一个
	struct DiskLcaResult {
		/*	对于sync_candidates.doc_ids:
			(doc_id, index_in_sstable)，这些doc_id是预处理后至少出现在两个内存 shard / SSTable 文件中的集合，
			index_in_sstable是这个doc_id在其sstable中所处的位置，通过这个位置可以在parser中获取对应的信息，也可以在bitmap中找到其对应的bit范围
			index_in_sstable以0开始计数，例如doc_id 10 在sstable中是第5个，则index_in_sstable为4

			parser_ids: (parser_id, parser_range_for_doc_ids) 
			pair.first是parsers的id(指示用了parsers中的哪一个parser)，
			pair.second是该parser在doc_ids中存在的最大的doc_id在doc_ids中的位置，即doc_ids中的[parser_ids[i-1].second,parser_ids[i].second)范围内的doc_id都是属于parser_ids[i].first对应的parser的


			bitmap_lca和bitmap_lca_to_root都是位图形式存储的lca节点信息，是包含整个sstable中所有文档的lca节点信息的，不只有doc_ids中的那些文档

			例如 ： 
			在sstable中doc_list是 [1 3 7] [11 12] [14 18] 分别属于3个parser
			DiskQueryResult中的doc_ids是 (1,0) (7,2) (12,1) (18,1)  ，其中（1，0）代表的是 doc_id 1 在parser 0 的sstable中是第0个文档，doc_id 12 在parser 1 的sstable中是第1个文档，以此类推
			parser_ids是 (0,2) (1,3) (2,4) ，代表的是 doc_ids中的[0,2)范围内的doc_id属于parser 0，[2,3)范围内的doc_id属于parser 1，[3,4)范围内的doc_id属于parser 2	
			即 doc_id 1 和 doc_id 7 属于 parser 0， doc_id 12 属于 parser 1， doc_id 18 都属于 parser 2
		*/
		DiskSyncCandidates sync_candidates;
		size_t parser_ids_index = 0; // 当前遍历到parser_ids中的第几个了
		std::vector<std::vector<uint64_t>> bitmap_lca; // 每个parser的lca的bitmap（与bitmap_lca_to_root等长，均为lca的include_null_count位）
		std::vector<std::vector<uint64_t>> bitmap_lca_to_root; // 每个parser的lca到root的k=1 level mask（doc边界run-start编码）
		std::vector<std::shared_ptr<DocumentSSTableParser>> parsers;
		std::vector<FileMetaData*> file_metadata; // parser_id -> immutable SSTable metadata
		// lca是非叶子(GROUPARRAY)节点，builder不为非叶子写null_mask，故lca无null，bitmap_lca即全部lca节点（无需PDEP）
		DiskLcaResult(
			DiskSyncCandidates sync_candidates,
			std::vector<std::shared_ptr<DocumentSSTableParser>> parsers)
			: sync_candidates(std::move(sync_candidates)), parsers(std::move(parsers)) {
				// 注意: 上面已 std::move 了同名形参 parsers，构造体内的无限定 parsers 指向已被
				// move 空的形参(size=0)，必须用 this->parsers（成员）来取真实数量。
				bitmap_lca.resize(this->parsers.size());
				bitmap_lca_to_root.resize(this->parsers.size());
			}
	};
	struct DiskXYResult {
		// Full physical-document index used by the regular bitmap projection path.
		std::shared_ptr<std::vector<std::pair<doc_id_t, size_t>>> doc_ids;
		std::shared_ptr<std::vector<std::pair<size_t, size_t>>> parser_ids;
		// Subset of file-local locations that require cross-source LCA OR.
		DiskSyncCandidates sync_candidates;
		std::vector<std::shared_ptr<DocumentSSTableParser>> parsers;
		std::vector<FileMetaData*> file_metadata; // parser_id -> immutable SSTable metadata
		std::vector<std::vector<uint64_t>> bitmap_xy; // 每个parser的xy的bitmap
		DiskXYResult(
			std::shared_ptr<std::vector<std::pair<doc_id_t, size_t>>> doc_ids,
			std::shared_ptr<std::vector<std::pair<size_t, size_t>>> parser_ids,
			std::vector<std::shared_ptr<DocumentSSTableParser>> parsers)
			: doc_ids(std::move(doc_ids)), parser_ids(std::move(parser_ids)), parsers(std::move(parsers)) {
				// 同上：无限定 parsers 是已被 move 空的形参，必须用 this->parsers（成员）取数量。
				bitmap_xy.resize(this->parsers.size());
			}
	};

	

	// 在内存的x->lca->y过滤过程中的符合当前已筛选条件的所有lca节点信息
	struct MemoryLcaNodeInfo {
		std::vector<std::pair<doc_id_t, idx_t>> doc_ids[2]; // (doc_id, pool_index)，存的是内存中所有的doc_id及其在内存中的pool_index。当前所有内存 shard（active + pending）的 doc 统一放在 doc_ids[0]，slot[1] 保留未用。
		std::vector<DocumentShard*> doc_shards[2]; // 与 doc_ids 一一对应，指示每个 doc 所在的内存 shard（active 或某个 pending immutable shard），pool_index 是相对该 shard 的下标。
		// The per-document pointers above are intentionally non-owning for a
		// compact bitmap state. Keep every shard represented by the state alive:
		// a concurrent flush removes a pending shard from Version, which would
		// otherwise leave a query that has already captured its raw pointer with
		// a dangling reference during LCA/Y projection or aggregation.
		std::vector<std::shared_ptr<DocumentShard>> shard_keepalive;
		std::shared_ptr<const SyncCandidateSet> sync_candidates;
		std::vector<std::pair<uint16_t, bool>> lca_index_in_json_field_pool; // 内存中的lca节点在json解析成的树结构中的节点id及其过滤结果
		std::vector<size_t> lca_index_ranges[2]; // 跟doc_ids一一对应，存储属于每个doc_id的lca_index在lca_index_in_json_field_pool中的索引范围
		// [lca_index_ranges[i - 1], lca_index_ranges[i])范围内的lca_index属于doc_ids[i]中的doc_id
	};
	// 在内存的x->lca->y过滤过程中的符合当前已筛选条件的所有x或者y节点信息
	struct MemoryXYNodeInfo {
		std::vector<std::pair<doc_id_t, idx_t>> doc_ids[2]; // (doc_id, pool_index)，存的是内存中所有的doc_id及其在内存中的pool_index。当前所有内存 shard（active + pending）的 doc 统一放在 doc_ids[0]，slot[1] 保留未用。
		std::vector<DocumentShard*> doc_shards[2]; // 与 doc_ids 一一对应，指示每个 doc 所在的内存 shard（active 或某个 pending immutable shard），pool_index 是相对该 shard 的下标。
		std::vector<std::shared_ptr<DocumentShard>> shard_keepalive;
		std::shared_ptr<const SyncCandidateSet> sync_candidates;
		std::vector<uint16_t> xy_index_in_json_field_pool;
		std::vector<size_t> xy_index_ranges[2]; // 跟doc_ids一一对应，存储属于每个doc_id的xy_index在xy_index_in_json_field_pool中的索引范围
		// [xy_index_ranges[i - 1], xy_index_ranges[i])范围内的xy_index属于doc_ids[i]中的doc_id
	};

	// 元素级选择结果（GROUP BY Stage 1）：一个 doc 内被 x->lca->y 过滤选中的 y 元素下标列表。
	// positions 为 y 字段在该 doc 内的「include-null 元素下标」（与该 doc 的
	// positions_by_field_id[y] / SSTable 中 y 的 include-null 出现序一致），
	// 跨层（内存 + 各磁盘层）按左对齐前缀语义做并集(OR)合并，升序去重。
	// 该下标空间与 ProjectedElements 返回向量的下标空间一致：
	// 对同为 lca 元素叶子子字段的任意字段 f，下标 k 指向同一个 lca 元素。
	struct ElementSelection {
		doc_id_t doc_id;
		std::vector<uint32_t> positions;
	};

	// Stage 2 engine-side GROUP BY contract. COUNT means COUNT(*); SUM/MIN/MAX
	// ignore null payloads. Keys preserve their schema type.
	enum class GroupAggregateOp : uint8_t { COUNT, SUM, MIN, MAX };
	struct GroupAggregateSpec {
		field_type_t field_id = 0;
		GroupAggregateOp op = GroupAggregateOp::SUM;
	};
	using GroupAggregateKey = std::variant<int64_t, double, std::string>;
	struct GroupAggregateBucket {
		uint64_t count = 0;
		std::vector<double> values;
		std::vector<uint8_t> present;
	};
	struct GroupAggregateResult {
		std::map<GroupAggregateKey, GroupAggregateBucket> groups;
	};

	// Generic hierarchy-aware aggregation. granularity_field_id identifies the
	// GROUPARRAY node whose instances are input rows; ROOT_GRANULARITY means one
	// input row per document. Fields may live on that row, an ancestor, or below
	// it. Descendant SUM consumes every value in the row subtree.
	static constexpr field_type_t ROOT_GRANULARITY =
		std::numeric_limits<field_type_t>::max();
	using HierarchicalValue = std::variant<int64_t, double, std::string>;
	struct HierarchicalPredicate {
		field_type_t field_id = 0;
		ValueFilterType op = ValueFilterType::EQUAL;
		HierarchicalValue value = int64_t{0};
		// For string membership predicates (for example a set of phone prefixes).
		std::vector<std::string> any_prefix;
		// Optional exact membership set and correlated field comparison. Predicates
		// on the same field are evaluated against the same candidate value.
		std::vector<HierarchicalValue> any_value;
		field_type_t compare_field_id = ROOT_GRANULARITY;
		int64_t compare_string_time_offset_seconds = 0;
	};
	struct HierarchicalKeySpec {
		field_type_t field_id = 0;
		size_t prefix_length = 0; // 0 keeps the complete value.
	};
	struct HierarchicalAggregateSpec {
		field_type_t field_id = 0; // ignored by COUNT
		GroupAggregateOp op = GroupAggregateOp::SUM;
	};
	struct HierarchicalHaving {
		size_t aggregate_index = 0;
		ValueFilterType op = ValueFilterType::GREATER_THAN;
		double value = 0;
	};
	struct HierarchicalAggregatePlan {
		field_type_t granularity_field_id = ROOT_GRANULARITY;
		std::vector<HierarchicalPredicate> predicates;
		std::vector<HierarchicalKeySpec> keys;
		std::vector<HierarchicalAggregateSpec> aggregates;
		std::optional<HierarchicalHaving> having;
	};
	using HierarchicalGroupKey = std::vector<HierarchicalValue>;
	struct HierarchicalGroupKeyLess {
		bool operator()(const HierarchicalGroupKey& a,
			const HierarchicalGroupKey& b) const;
	};
	struct HierarchicalAggregateResult {
		std::map<HierarchicalGroupKey, GroupAggregateBucket,
			HierarchicalGroupKeyLess> groups;
		size_t sstable_passes = 0;
		size_t layered_doc_count = 0;
		size_t tombstone_doc_count = 0;
		// Kept as an explicit diagnostic for callers that distinguish the
		// columnar clean-disk path from a legacy per-document MVCC fallback.
		// The current executor does not use that fallback, so it remains false
		// unless a future implementation explicitly marks one.
		bool used_mvcc_fallback = false;
	};

	// Explicit execution state for chained bitmap predicates.  Bitmaps use a
	// logical element-position space (never a doc-id set); the per-stage
	// metadata is retained so a following predicate can project through its
	// recorded LCA instead of rescanning the destination column.
	struct BitmapChainStage {
		field_type_t field_id = 0;
		ValueFilterType op = ValueFilterType::EQUAL;
		FieldType field_type = FieldType::NIL;
		field_type_t lca_field_id = ROOT_GRANULARITY;
		std::vector<field_type_t> lca_path;
		std::vector<uint64_t> bitmap;
		std::vector<std::pair<uint32_t, uint32_t>> doc_boundaries;
		std::vector<std::pair<uint64_t, uint64_t>> visible_versions;
	};
	struct BitmapChainState {
		field_type_t current_field = ROOT_GRANULARITY;
		field_type_t current_lca = ROOT_GRANULARITY;
		std::vector<uint64_t> current_bitmap;
		std::vector<BitmapChainStage> stages;
		std::vector<MemoryXYNodeInfo> memory_candidates;
		std::vector<DiskXYResult> disk_candidates;
		bool initialized = false;
	};
	using BitmapExprId = uint64_t;
	struct ProjectionMemoKey {
		BitmapExprId expression_id = 0;
		field_type_t lca_field_id = ROOT_GRANULARITY;
		bool operator==(const ProjectionMemoKey& other) const {
			return expression_id == other.expression_id && lca_field_id == other.lca_field_id;
		}
	};
	struct ProjectionMemoKeyHash {
		size_t operator()(const ProjectionMemoKey& key) const {
			return std::hash<BitmapExprId>{}(key.expression_id) ^
				(std::hash<field_type_t>{}(key.lca_field_id) + 0x9e3779b9 +
				 (std::hash<BitmapExprId>{}(key.expression_id) << 6));
		}
	};
	struct CachedLcaProjection {
		field_type_t lca_field_id = ROOT_GRANULARITY;
		std::shared_ptr<const MemoryLcaNodeInfo> memory;
		std::shared_ptr<const std::vector<DiskLcaResult>> disk;
	};
	// 一次 x→lca→y 管线内的「LCA 元素逻辑对齐」：把每个来源的本地 LCA 出现下标
	// 映射到规范来源（最新可见版本）的下标空间。更新语义保证旧元素复用旧 pk、
	// 新元素在父实例内追加，因此 pk 路径（逻辑身份）跨版本稳定；而 doc 内的
	// 出现位置会因向较早父实例追加而整体错位（O1/L1,O2/L1 -> O1/L1,O1/L2,O2/L1）。
	struct LcaElementAlignment {
		// 本地 LCA 出现下标 → 规范下标；UINT32_MAX 表示该元素不在规范来源中。
		std::unordered_map<const DocumentEntry*, std::vector<uint32_t>> mem_to_canonical;
		std::unordered_map<const DocumentSSTableParser*, std::vector<uint32_t>> disk_to_canonical;
	};
	struct BitmapExecutionContext {
		BitmapExprId next_expression_id = 1;
		std::unordered_map<ProjectionMemoKey, std::shared_ptr<const CachedLcaProjection>, ProjectionMemoKeyHash> lca_memo;
		BitmapExprId new_expression() { return next_expression_id++; }
	};
	// Immutable layout derived from one Version snapshot. Parser instances are
	// intentionally excluded: their read buffers are mutable, so each
	// Transaction creates its own lightweight parser handles over these sources.
	struct CollectionQueryLayout {
		collection_id_t collection_id = 0;
		Version* version_identity = nullptr;
		std::vector<std::vector<FileMetaData*>> level_files;
		std::vector<std::vector<std::shared_ptr<const std::vector<doc_id_t>>>> level_file_doc_order;
		std::vector<std::vector<std::shared_ptr<const SstableFileLayout>>> level_file_layouts;
		std::vector<std::vector<std::vector<std::shared_ptr<const SstableFieldLayout>>>> level_field_layouts;
		std::vector<std::shared_ptr<std::vector<std::pair<doc_id_t, size_t>>>> level_doc_ids;
		std::vector<std::shared_ptr<std::vector<std::pair<size_t, size_t>>>> level_parser_ids;
		std::unordered_map<doc_id_t, int> disk_file_count;
		std::shared_ptr<const SyncCandidateSet> disk_sync_candidates;
	};

	// Reusable result of one or more X -> LCA -> Y operators.  The current Y
	// bitmap is deliberately kept as engine state so it can either be filtered
	// by the next operator or forked into several unfiltered projections.
	struct BitmapXYState {
		field_type_t field_id = ROOT_GRANULARITY;
		MemoryXYNodeInfo memory;
		std::vector<DiskXYResult> disk;
		std::shared_ptr<BitmapExecutionContext> context;
		BitmapExprId expression_id = 0;
		bool initialized = false;
	};

	// A fused aggregate shares the physical SSTable/document traversal among
	// several compatible bitmap projections. COUNT never reads a value column.
	enum class BitmapAggregateOp : uint8_t { COUNT, SUM };
	struct BitmapAggregateSpec {
		const BitmapXYState* state = nullptr;
		BitmapAggregateOp op = BitmapAggregateOp::SUM;
	};

	class Transaction
	{
	public:
		Transaction() = delete;
		Transaction& operator=(const Transaction&) = delete;
		Transaction(const Transaction& txn) = delete;
		Transaction(time_t _write_epoch, time_t _read_epoch,
			DB* db, Version* _version, time_t pos = -1);
		Transaction(Transaction&& txn);
		~Transaction();

		doc_id_t AddDocument(collection_id_t collection_id, document_t document);
		void UpdateDocument(collection_id_t collection_id, document_t document);

		// Positional local update for keyless nested schemas: target the document
		// by internal doc_id and the leaf by its array positions (a_idx, b_idx).
		// All repeated groups without a business key are matched by position.
		void UpdateDocumentAtPath(collection_id_t collection_id, doc_id_t doc_id,
			uint32_t a_idx, uint32_t b_idx, field_type_t leaf_field, uint64_t value);

		/// mergeTraverse: 归并遍历 UpdateTree 和存储层某一层的树结构。
		/// 作用：为 update_tree 中的每个非叶子(lca)节点解析对齐 pk——
		///   - 按业务key在该层匹配到已有元素则记录 resolved_pk（首个命中的最新层为准）；
		///   - 同时累计 group_max_pk（同父同字段下已存在的最大 pk，跨层取最大）。
		/// 注意：单层 miss 不代表新增（partial version 下旧元素可能只在更旧层），
		/// 因此本函数不在 miss 时标记新增，须由调用方遍历所有层后在 assignLcaPks 中收尾。
		static void mergeTraverse(UpdateTree& update_tree, size_t update_node_idx,
		                          StorageTreeView& storage_view, size_t storage_node_idx);

		/// assignLcaPks: 遍历所有存储层完成后调用，将对齐 pk 写回 update_entry。
		///   - 已匹配(resolved)的 lca 元素复用其 resolved_pk；
		///   - 未匹配(新增)的 lca 元素按 update 顺序追加 group_max_pk+1、+2 ...
		static void assignLcaPks(UpdateTree& update_tree, DocumentEntry& entry,
		                         size_t update_node_idx);
		void DeleteDocument(collection_id_t collection_id, doc_id_t doc_id);
		std::shared_ptr<DocumentEntry> GetDocument(Collection* collection, doc_id_t doc_id, time_t timestamp = 0);
		size_t GetDocumentCount(collection_id_t collection_id);

		// 查询接口：以属性 x 上的过滤条件筛选，返回其祖先 lca 下、属性 y 被选中的文档 doc_id 列表。
		// 语义：一个文档只要有【任意】一个 x 值满足 filter_x，则该文档（及其对应 lca 下的 y 节点）被选中。
		// 跨层（内存更新版 + 磁盘各层基线版）同一 doc 的结果按位置并集（OR）合并。
		// 返回: 去重且升序的 doc_id 列表。
		template<typename T>
		std::vector<doc_id_t> QueryDocuments(collection_id_t collection_id,
			field_type_t field_id_x, field_type_t field_id_y, ValueFilter<T> filter_x);

		// ==================== GROUP BY Stage 1：元素级选择 + 按列取值 ====================

		// 与 QueryDocuments 完全相同的过滤路径（x->lca->y + 跨层位图互通），
		// 但不把结果压缩成 "any-bit -> doc_id"，而是保留每个 doc 内被选中的 y 元素下标。
		// 约束与 QueryDocuments 相同：LCA(x,y) 必须是 GROUPARRAY 元素级（不支持 root 级 LCA）。
		// 返回按 doc_id 升序的 ElementSelection 列表。
		template<typename T>
		std::vector<ElementSelection> QueryElements(collection_id_t collection_id,
			field_type_t field_id_x, field_type_t field_id_y, ValueFilter<T> filter_x);

		// field_id_y and group/aggregate fields must share the same include-null
		// element index space (normally sibling leaves under one GROUPARRAY).
		template<typename T>
		GroupAggregateResult GroupByAggregate(collection_id_t collection_id,
			field_type_t field_id_x, field_type_t field_id_y, ValueFilter<T> filter_x,
			field_type_t group_field_id, const std::vector<GroupAggregateSpec>& aggregates);

		// Aggregate directly from the final X->LCA->Y bitmap. The method never
		// materializes a document or walks doc_id candidates; disk values are
		// fetched only for set bits in DiskXYResult::bitmap_xy.
		DocumentSSTableParser::BitmapAggregateResult AggregateBitmapField(
			collection_id_t collection_id, field_type_t field_id,
			const MemoryXYNodeInfo& memory_result,
			const std::vector<DiskXYResult>& disk_result);

		// Start a chain from an all-ones X bitmap and apply the X predicate once.
		template<typename T>
		BitmapXYState StartBitmapFilter(collection_id_t collection_id,
			field_type_t field_id_x, field_type_t field_id_y, ValueFilter<T> filter_x);

		// Execute X_filter -> LCA -> Y_filter as one bitmap operator. The Y
		// predicate is applied to projected Y positions before the state is
		// returned, so callers can fan out the same filtered positions without a
		// second predicate pass.
		template<typename TX, typename TY>
		BitmapXYState StartBitmapFilterWithYFilter(collection_id_t collection_id,
			field_type_t field_id_x, ValueFilter<TX> filter_x,
			field_type_t field_id_y, ValueFilter<TY> filter_y);

		// Consume an already selected X bitmap, apply one new predicate to X, and
		// project the surviving LCA elements to Y.
		template<typename T>
		BitmapXYState ContinueBitmapFilter(collection_id_t collection_id,
			BitmapXYState state, field_type_t field_id_y, ValueFilter<T> filter_x);

		// Fork/project an already filtered X bitmap to Y without reading or
		// filtering X again.  This is the aggregation fan-out primitive.
		BitmapXYState ProjectBitmap(collection_id_t collection_id,
			BitmapXYState state, field_type_t field_id_y);

		DocumentSSTableParser::BitmapAggregateResult AggregateBitmapField(
			collection_id_t collection_id, const BitmapXYState& state);

		std::vector<DocumentSSTableParser::BitmapAggregateResult> AggregateBitmapBatch(
			collection_id_t collection_id, const std::vector<BitmapAggregateSpec>& specs);

		// Count logical selected elements. Duplicate physical representations of
		// the same (doc_id, element position) across MVCC layers count once.
		uint64_t CountBitmapElements(collection_id_t collection_id,
			const BitmapXYState& state);

		HierarchicalAggregateResult HierarchicalAggregate(
			collection_id_t collection_id, const HierarchicalAggregatePlan& plan);

		// Generic chained execution entry point.  Predicates are evaluated in
		// the supplied order and the final logical bitmap is projected to the
		// requested hierarchy before columnar aggregation.
		HierarchicalAggregateResult ExecuteBitmapChain(
			collection_id_t collection_id, const HierarchicalAggregatePlan& plan);

		// 取单个 doc 指定字段的全部元素值（按 include-null 元素序，即 QueryElements
		// positions 的下标空间），跨层做元素级 MVCC 合并：
		//   - base = 最新可见版本（内存 active -> pending -> 磁盘各层 新->旧 首个命中层）；
		//   - base 中为 null 的位置（局部更新未触及的叶子）由更旧层 新->旧 回填首个非 null；
		//   - 内存/磁盘最新命中为墓碑时返回空向量（doc 已删除）。
		// 返回 [field][element] 的原始字符串值（null 为 std::nullopt），
		// 数值类型为文本形式（DOUBLE 磁盘侧按 %.17g 格式化，可 strtod 精确往返）。
		// Project only bitmap-selected LCA elements. Returned field vectors are
		// compressed to selection order, so callers never materialize unselected
		// sibling elements or complete documents.
		std::map<doc_id_t, std::vector<std::vector<std::optional<std::string>>>> ProjectedElements(
			collection_id_t collection_id, const std::vector<ElementSelection>& selections,
			const std::vector<field_type_t>& fields);

		// 单字段类型化便捷包装（按 V 解析文本值）。
		template<typename V>
		std::vector<std::optional<V>> GetDocFieldValues(collection_id_t collection_id,
			doc_id_t doc_id, field_type_t field_id);

	private:
		std::vector<std::vector<std::optional<std::string>>> project_doc_fields(
			collection_id_t collection_id, doc_id_t doc_id, const std::vector<field_type_t>& fields);
		time_t write_epoch;
		time_t read_epoch;
		time_t time_pos;
		DB* db;
		Version* version;
		bool valid = true;
		std::shared_ptr<CollectionQueryLayout> query_layout;
		std::vector<std::vector<std::shared_ptr<DocumentSSTableParser>>> query_parsers;
		// 最近一次 run_x_to_y_pipeline 的 LCA 元素对齐（仅 QueryElements 使用）。
		std::unordered_map<doc_id_t, std::shared_ptr<const LcaElementAlignment>> last_lca_element_alignment;

		template<typename T>
		std::pair<MemoryXYNodeInfo, std::vector<DiskXYResult>> filter_from_x_to_y(Collection* collection, field_type_t field_id_x, field_type_t field_id_y,
		ValueFilter<T>& filter_x, std::vector<DiskXYResult>& disk_x_results, MemoryXYNodeInfo& memory_xy_node_info, time_t read_epoch,
			bool apply_x_filter = true, bool sync_layers = true,
			std::shared_ptr<BitmapExecutionContext> context = nullptr,
			BitmapExprId expression_id = 0);

		// QueryDocuments / QueryElements 共用的前置管线：
		// 枚举磁盘各层文件 + 内存 active/pending 所有 doc，统计跨层交集，
		// 构造 DiskXYResult(x 全 1 位图) + MemoryXYNodeInfo(x 节点)，执行 filter_from_x_to_y。
		// 返回 (内存 y 结果, 磁盘各层 y 结果)，由调用方决定如何收集（doc 级 any-bit 或元素级 positions）。
		template<typename T>
		std::pair<MemoryXYNodeInfo, std::vector<DiskXYResult>> run_x_to_y_pipeline(
			Collection* collection, field_type_t field_id_x, field_type_t field_id_y, ValueFilter<T> filter_x);

		void sync_multi_layer_doc_ids(Collection* collection, field_type_t lca_field_id, MemoryLcaNodeInfo& memory_lca_node_info,
			std::vector<DiskLcaResult>& disk_results, time_t read_epoch);
		std::shared_ptr<const SstableLcaBoundaryIndex> ensure_lca_boundary_index(
			FileMetaData* file, DocumentSSTableParser& parser, field_type_t lca_field_id,
			const std::vector<uint64_t>* boundary_mask = nullptr);
		std::shared_ptr<CollectionQueryLayout> get_or_build_query_layout(Collection* collection);

		template<typename T>
		std::shared_ptr<MemoryLcaNodeInfo> get_memory_lca_node_info_from_memory_xy_node_info(Collection* collection, MemoryXYNodeInfo& memory_xy_node_info, field_type_t field_id_xy, field_type_t field_id_lca, ValueFilter<T>& value_filter, time_t time, bool apply_x_filter);

		std::shared_ptr<MemoryXYNodeInfo> get_memory_xy_node_info_from_memory_lca_node_info(Collection* collection, MemoryLcaNodeInfo& memory_lca_node_info, field_type_t field_id_xy, field_type_t field_id_lca);

	template<typename T>
	T string_to_value(const std::string& str);

	/// 获取 doc_id 的旧版本完整 DocumentEntry（内存 active→pending→SSTable，取第一个命中的最新版本）。
	/// 用于 UpdateDocument 时与 partial update 合并成完整树。返回 nullptr 表示未找到或已删除。
	std::shared_ptr<const DocumentEntry> lookupDocument(DocumentCollection* collection, doc_id_t doc_id,
		time_t timestamp, bool latest);


	};
}
