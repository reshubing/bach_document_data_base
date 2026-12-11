#pragma once

#include <atomic>
#include <array>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <set>
#include <vector>
#include <folly/ConcurrentSkipList.h>
#include "BLEND/utils/types.h"
#include "BLEND/utils/Options.h"
#include "BLEND/utils/ConcurrentArray.h"
#include "BLEND/utils/wp_shared_mutex.h"
#include "DocumentEntry.h"

namespace BLEND
{
	// 前向声明
	struct DocumentShard;

	// 字段定义
	struct FieldDefinition {
		std::string name;           // 字段名
		FieldType type;             // 字段类型
		bool is_primary;            // 是否为主键字段
		bool nullable;              // 是否可为空

		FieldDefinition() : type(FieldType::STRING), is_primary(false), nullable(true) {}
		FieldDefinition(const std::string& n, FieldType t, bool primary = false, bool null = true)
			: name(n), type(t), is_primary(primary), nullable(null) {}
	};

	// 集合Schema定义
	struct CollectionSchema {
		// A pair of fields in two independent top-level branches has the
		// document root as its logical LCA.  The root is not materialized as a
		// schema field, so use the same sentinel as Transaction's
		// ROOT_GRANULARITY instead of silently returning field 0 (c_id).
		static constexpr field_type_t ROOT_LCA = std::numeric_limits<field_type_t>::max();
		std::vector<FieldDefinition> fields;                    // 所有字段定义
		std::vector<std::string> primary_key_fields;           // 主键字段名列表（支持复合主键）
		std::unordered_map<std::string, size_t> field_index;   // 字段名到fields中的下标的映射，即fields[field_index[field_name]].name = field_name
		std::vector<size_t> pre;  // 嵌套关系，pre[i] 是字段i的父字段索引，SIZE_MAX 表示根级
		std::vector<uint8_t> high;  // 记录树高，high[i] 是字段i的树深度
		std::vector<bool> is_leaf;  // 是否为叶子节点，is_leaf[i] 是字段i是否为叶子节点
		std::vector<bool> is_update_field;  // 是否为更新字段，is_update_field[i] 是字段i是否为更新字段
		std::map<std::pair<size_t, size_t>, size_t> lca_map; // lca_map[std::make_pair(field_id_x, field_id_y)] = lca_high
		// 每个 GROUPARRAY(lca) 字段的"嵌套主键子字段"field_id（业务key来源）。
		// nested_pk_field[grouparray_field_id] = 子字段 field_id；非 GROUPARRAY 或无嵌套主键为 (field_type_t)-1。
		std::vector<field_type_t> nested_pk_field;
		static constexpr field_type_t NO_NESTED_PK = static_cast<field_type_t>(-1);
		
		CollectionSchema() : fields(), primary_key_fields(), field_index(), pre(), high(), is_leaf(), is_update_field() {}
		CollectionSchema(std::vector<FieldDefinition> fields, std::vector<std::string> primary_key_fields, std::unordered_map<std::string, size_t> field_index, std::vector<size_t> pre, std::vector<uint8_t> high) : fields(fields), primary_key_fields(primary_key_fields), field_index(field_index), pre(pre), high(high) {

		}
		field_type_t getLCA(field_type_t field_id_x, field_type_t field_id_y) const {
			auto it = lca_map.find(std::make_pair(field_id_x, field_id_y));
			if (it != lca_map.end()) {
				return it->second;
			}
			return ROOT_LCA;
		}

		// 返回某 GROUPARRAY(lca) 字段的嵌套主键子字段 field_id；无则返回 NO_NESTED_PK。
		field_type_t getNestedPk(field_type_t grouparray_field_id) const {
			if (grouparray_field_id < nested_pk_field.size()) {
				return nested_pk_field[grouparray_field_id];
			}
			return NO_NESTED_PK;
		}

		// 自动为每个 GROUPARRAY 字段推导嵌套主键子字段：
		// 取声明顺序中该 GROUPARRAY 的第一个叶子子字段作为业务key来源
		// （与既有数据布局一致，如 c_orders->o_id、o_orderline->ol_number）。
		void build_nested_pk_field() {
			size_t nf = fields.size();
			nested_pk_field.assign(nf, NO_NESTED_PK);
			for (size_t f = 0; f < nf; ++f) {
				if (fields[f].type != FieldType::GROUPARRAY) continue;
				for (size_t c = 0; c < nf; ++c) {
					if (c < pre.size() && pre[c] == f &&
						c < is_leaf.size() && is_leaf[c]) {
						nested_pk_field[f] = static_cast<field_type_t>(c);
						break; // 声明顺序第一个叶子子字段
					}
				}
			}
		}

		// 根据 pre[] 树结构为任意 (x, y) 计算 LCA 的 field_id 并填充 lca_map。
		// LCA 定义为 x、y 在 schema 树上的最深公共祖先字段（含自身；若 y 是 x 的后代则 LCA=x）。
		// 若两者无公共真实祖先（各自到虚拟根都不相交），则不写入 lca_map（getLCA 返回 0）。
		void build_lca_map() {
			lca_map.clear();
			size_t nf = fields.size();
			if (pre.size() < nf) return;
			// 预计算每个字段从自身到根的祖先链（自底向上，含自身）
			std::vector<std::vector<size_t>> anc(nf);
			for (size_t f = 0; f < nf; f++) {
				size_t c = f;
				while (c != SIZE_MAX) {
					anc[f].push_back(c);
					if (c >= pre.size()) break;
					c = pre[c];
				}
			}
			for (size_t x = 0; x < nf; x++) {
				for (size_t y = 0; y < nf; y++) {
					// anc[y] 自 y 向根排序，第一个同时属于 anc[x] 的即为最深公共祖先
					for (size_t a : anc[y]) {
						bool in_x = false;
						for (size_t b : anc[x]) { if (b == a) { in_x = true; break; } }
						if (in_x) { lca_map[std::make_pair(x, y)] = a; break; }
					}
				}
			}
		}

		// 会返回schema树中从lca到x的路径，需要保证field_id_lca一定是field_id_x的祖先
		std::vector<size_t> get_path_from_lca_to_x(size_t field_id_lca, size_t field_id_x) const {
			std::vector<size_t> path;
			size_t current_field_id = field_id_x;
			while (current_field_id != field_id_lca) {
				if (pre[current_field_id] == SIZE_MAX) {
					throw std::runtime_error("field_id_lca is not the ancestor of field_id_x");
				}
				path.push_back(current_field_id);
				current_field_id = pre[current_field_id];
			}
			path.push_back(field_id_lca);
			std::reverse(path.begin(), path.end());
			return path;
		}
	};

	// 主键值类型（复合主键使用|分隔的字符串形式）
	using PrimaryKeyValue = std::string;

	// 主键比较器，用于跳表排序
	struct PrimaryKeyComparator {
		bool operator()(const std::pair<PrimaryKeyValue, doc_id_t>& a,
					   const std::pair<PrimaryKeyValue, doc_id_t>& b) const {
			return a.first < b.first;
		}

		bool operator()(const PrimaryKeyValue& a, const PrimaryKeyValue& b) const {
			return a < b;
		}
	};

	// 主键索引：primary_key -> doc_id映射
	struct PrimaryKeyIndex {
		// 主跳表：存储所有主键映射
		std::shared_ptr<folly::ConcurrentSkipList<
			std::pair<PrimaryKeyValue, doc_id_t>,
			PrimaryKeyComparator
		>> key_to_doc_id;

		// 统计信息
		std::atomic<size_t> total_entries;

		PrimaryKeyIndex()
			: total_entries(0) {
			key_to_doc_id = folly::ConcurrentSkipList<std::pair<PrimaryKeyValue, doc_id_t>, PrimaryKeyComparator>::createInstance();
		}

		~PrimaryKeyIndex() = default;
	};

	// 前向声明 ShardParser（在 DocumentShard 定义之前）
	class ShardParser;

	// 文档分片
	struct DocumentShard
	{
        // todo() 更新时，doc放doc_pool，doc_id->idx放primary_index（primary_index改为docId_index），以及field_indexes同时插入
        // 这个地方不能好几个锁，会死锁
		collection_id_t collection_id;
		shard_id_t shard_id;        // 分片ID，内存一共两个分片，一个分片落盘的时候就把事务插入到另一个分片

		ConcurrentArray<DocumentEntry> doc_pool;  // 文档数据池

		doc_id_t doc_id_b = MAXDOCID;          // 这个shard中最小的doc_id
		doc_id_t doc_id_e = 0;          // 这个shard中最大的doc_id

		// 主索引：doc_id → pool_index
		std::shared_ptr<folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>> doc_id2pool_index;

	wp_shared_mutex mutex;
	size_t memory_usage;
	bool immutable;
	// 是否含有更新版本（is_new_doc=false 写入的版本，树带 null 洞）。
	// flush 时仅当为 true 才需要与 L0 基线归并（全新文档的树是完整的，无需回填）。
	bool has_update_versions = false;
	time_t min_time = std::numeric_limits<time_t>::max();  // shard中最早的文档时间戳
	time_t max_time = 0;  // shard中最晚的文档时间戳

		DocumentShard(collection_id_t coll_id, shard_id_t s_id);
		~DocumentShard() = default;

		size_t get_memory_usage() {return memory_usage;};

		// 获取指定doc_id的DocumentEntry（用于归并时）
		DocumentEntry* get_entry(doc_id_t doc_id);

		// 无锁版本：直接访问 doc_pool，调用者必须持有 mutex（shared 或 exclusive）
		// 用于 mergeTraverse 等场景，避免 shared_mutex 不可递归共享锁导致的死锁，
		// 同时保证遍历期间 entry 不被并发 add_document（unique_lock）修改。
		DocumentEntry* get_entry_unsafe(doc_id_t doc_id);
	};

	// ==================== ShardParser 适配器 ====================
	// 集成文档遍历功能，可以next()遍历shard中的文档（外层循环）
	class ShardParser
	{
	private:
		std::shared_ptr<DocumentShard> shard;
		std::shared_ptr<CollectionSchema> schema;
		DocumentEntry* current_entry;
		DocumentEntryParser* current_parser;
		std::shared_ptr<DocumentEntry> owned_entry;  // Owned copy of entry to avoid race conditions

		// 文档遍历状态（集成 ShardDocAccessor 功能）
		using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
		std::unique_ptr<SkipListType::Accessor> accessor;
		typename SkipListType::Accessor::iterator current_it;
		bool parser_owned;  // current_parser是否需要delete

	public:
		ShardParser(std::shared_ptr<DocumentShard> s, std::shared_ptr<CollectionSchema> sc)
			: shard(s), schema(sc), current_entry(nullptr), current_parser(nullptr),
			  owned_entry(nullptr), accessor(nullptr), parser_owned(false) {
			if (shard) {
				accessor = std::make_unique<SkipListType::Accessor>(shard->doc_id2pool_index);
				current_it = accessor->begin();
			}
		}

		~ShardParser() {
			if (parser_owned && current_parser) {
				delete current_parser;
			}
		}

		DocumentEntryParser* get_entry_parser(doc_id_t doc_id);

		// 文档遍历接口（集成 ShardDocAccessor）
		bool has_next() const {
			return current_it != accessor->end();
		}

		bool next() {
			// 修复：先自增再判断「新位置」是否有效。
			// 旧实现在 current_it 指向最后一个有效元素时仍返回 true，
			// 自增后落到 end()，调用方会得到 getNowDocId()==-1（MAXDOCID）的幽灵 doc。
			if (current_it == accessor->end()) {
				return false;
			}
			++current_it;
			return current_it != accessor->end();
		}

		std::pair<doc_id_t, idx_t> get_current() const {
			if (current_it != accessor->end()) {
				return *current_it;
			}
			return {-1, -1}; // 无效值
		}

		bool get_first() {
			current_it = accessor->begin();
			if (current_it != accessor->end()) {
				return true;
			}
			return false;
		}

		// 获取当前文档的parser
		// Returns a parser that owns a COPY of the entry to avoid race conditions
		DocumentEntryParser* get_current_parser() {
			auto current_pair = get_current();
			if (current_pair.first != -1 && current_pair.second != -1) {
				// Copy the entry while holding the lock to avoid race conditions
				DocumentEntry entry_copy;
				{
					std::shared_lock<wp_shared_mutex> lock(shard->mutex);
					if (current_pair.second >= shard->doc_pool.size()) {
						return nullptr;
					}
					entry_copy = shard->doc_pool[current_pair.second];
				}

				// Store the copy and create parser
				owned_entry = std::make_shared<DocumentEntry>(std::move(entry_copy));

				// Clean up old parser if needed
				if (current_parser && parser_owned) {
					delete current_parser;
				}

				current_parser = new DocumentEntryParser(owned_entry.get(), schema);
				parser_owned = true;
				return current_parser;
			}
			return nullptr;
		}

		// 兼容接口（为了与 DocumentSSTableParser 兼容）
		bool getNextDocMsg() { return has_next(); }
		doc_id_t getNowDocId() { return get_current().first; }
	};

	// 文档集合
	struct DocumentCollection
	{
		collection_id_t collection_id;
		std::string name;

		// 当前活跃的分片，满了之后移交给Version，然后创建新的空shard。
		// 使用 std::atomic<std::shared_ptr>：写侧切分片时整体替换句柄、读侧不持
		// collection->mutex 直接读，二者对同一句柄的并发读写必须原子化，否则是
		// data race（会触发旧 shard 控制块的 use-after-free / 引用计数错乱）。
		// 读 load(acquire) / 写 store(release)：切分片极稀有，读路径本就要拷贝
		// shared_ptr 保活，atomic 版仅多一次极轻量的内部 lock-bit CAS，是无锁并发
		// 读写的最优实现（比读侧上 shared_mutex 更便宜）。
		std::atomic<std::shared_ptr<DocumentShard>> active_shard;
		std::atomic<doc_id_t> next_doc_id;

		std::set<std::string> indexed_fields;
		wp_shared_mutex mutex;

		// P0-A: 主键分桶锁。add_new_document 中 "查主键→(未命中则)分配 doc_id→
		// 写主键索引" 这一串是 TOCTOU，必须对同一主键原子完成，否则并发写同一
		// 主键会各自 next_doc_id++ 拿到不同 doc_id，向主键索引/版本链插入两份，
		// 造成重复文档与 doc_id 不一致。按主键 hash 分桶：同一主键串行、不同主键
		// 并行，避免退化为全局串行。锁序固定 collection->mutex → pk_stripe →
		// shard->mutex，避免死锁。
		static constexpr size_t PK_STRIPE_COUNT = 256;  // 必须为 2 的幂
		std::array<std::mutex, PK_STRIPE_COUNT> pk_stripes;
		std::mutex& pk_stripe_for(const PrimaryKeyValue& key) {
			return pk_stripes[std::hash<PrimaryKeyValue>{}(key) & (PK_STRIPE_COUNT - 1)];
		}

		// 集合Schema定义
		std::shared_ptr<CollectionSchema> schema;

		// 主键索引：primary_key -> doc_id映射
		std::shared_ptr<PrimaryKeyIndex> primary_index;

		DocumentCollection(collection_id_t id, const std::string& n);
		~DocumentCollection() = default;

		std::shared_ptr<DocumentShard> get_active_shard() { return active_shard.load(std::memory_order_acquire); }

		// Schema管理
		void set_schema(const CollectionSchema& schema_def);

		// 主键相关方法
		doc_id_t find_doc_id_by_primary_key(const PrimaryKeyValue& primary_key);

	public:
		// CRUD操作
		doc_id_t add_new_document(const document_t& document, time_t now_time);
		doc_id_t add_document(DocumentEntry& entry, doc_id_t doc_id, time_t now_time, bool is_new_doc, const PrimaryKeyValue& primary_key);
		std::shared_ptr<document_t> get_document_json(doc_id_t doc_id, time_t now_time);
		std::shared_ptr<DocumentEntry> get_document_entry(doc_id_t doc_id, time_t now_time);
		// 返回内存中该 doc 的最新版本 entry（含删除标记版本）：
		//   - 返回非空且 deleted==true 表示内存中已删除（点查应停止并视为不存在）；
		//   - 返回非空且 deleted==false 表示存活；
		//   - 返回 nullptr 表示内存中不存在该 doc（应继续查 SSTable）。
		std::shared_ptr<DocumentEntry> get_newest_memory_entry(doc_id_t doc_id, time_t now_time);
		void delete_document(const PrimaryKeyValue& primary_key, time_t now_time);
		// 直接按 doc_id 写入删除标记（墓碑）版本，不依赖主键。
		void delete_document_by_doc_id(doc_id_t doc_id, time_t now_time);
	};

	// 文档集合管理器
	class DocumentCollectionManager
	{
	public:
		DocumentCollectionManager();
		~DocumentCollectionManager() = default;

		// 集合管理
		collection_id_t add_collection(const std::string& collection_name, const CollectionSchema& schema);
		void update_collection(const std::string& collection_name, const CollectionSchema& schema);
		std::shared_ptr<DocumentCollection> get_collection(collection_id_t collection_id);
		std::shared_ptr<DocumentCollection> get_collection(const std::string& collection_name);
		std::vector<std::shared_ptr<DocumentCollection>> get_all_collections();

	private:
		std::unordered_map<std::string, collection_id_t> collection_name_to_id;
		std::unordered_map<collection_id_t, std::shared_ptr<DocumentCollection>> collections;
		std::atomic<collection_id_t> next_collection_id;
		wp_shared_mutex manager_mutex;
	};
}
