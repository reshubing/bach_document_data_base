#pragma once

#include <atomic>
#include <memory>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <set>
#include <vector>
#include <folly/ConcurrentSkipList.h>
#include "BACH/utils/types.h"
#include "BACH/utils/Options.h"
#include "BACH/utils/ConcurrentArray.h"
#include "DocumentEntry.h"

namespace BACH
{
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
		std::vector<FieldDefinition> fields;                    // 所有字段定义
		std::vector<std::string> primary_key_fields;           // 主键字段名列表（支持复合主键）
		std::unordered_map<std::string, size_t> field_index;   // 字段名到fields中的下标的映射，即fields[field_index[field_name]].name = field_name
		std::vector<size_t> pre;  // 嵌套关系，pre[i] 是字段i的父字段索引，SIZE_MAX 表示根级
		std::vector<uint8_t> high;  // 记录树高，high[i] 是字段i的树深度
		std::vector<bool> is_leaf;  // 是否为叶子节点，is_leaf[i] 是字段i是否为叶子节点
		std::vector<bool> is_update_field;  // 是否为更新字段，is_update_field[i] 是字段i是否为更新字段
		std::map<std::pair<size_t, size_t>, size_t> lca_map; // lca_map[std::make_pair(field_id_x, field_id_y)] = lca_high
		
		CollectionSchema() : fields(), primary_key_fields(), field_index(), pre(), is_nested_primary(), high() {}
		CollectionSchema(std::vector<FieldDefinition> fields, std::vector<std::string> primary_key_fields, std::unordered_map<std::string, size_t> field_index, std::vector<size_t> pre, std::vector<bool> is_nested_primary, std::vector<size_t> high) : fields(fields), primary_key_fields(primary_key_fields), field_index(field_index), pre(pre), is_nested_primary(is_nested_primary), high(high) {
			
		}
		field_type_t getLCA(field_type_t field_id_x, field_type_t field_id_y) const {
			return lca_map[std::make_pair(field_id_x, field_id_y)];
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
			return path.reverse();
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

		size_t get_memory_usage() const;
	};

	// 文档分片
	struct DocumentShard
	{
        // todo() 更新时，doc放doc_pool，doc_id->idx放primary_index（primary_index改为docId_index），以及field_indexes同时插入
        // 这个地方不能好几个锁，会死锁
		collection_id_t collection_id;
		shard_id_t shard_id;        // 分片ID，内存一共两个分片，一个分片落盘的时候就把事务插入到另一个分片

		ConcurrentArray<DocumentEntry> doc_pool;  // 文档数据池

		// 主索引：doc_id → pool_index
		std::shared_ptr<folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>> doc_id2pool_index;

		std::shared_mutex mutex;
		size_t memory_usage;
		bool immutable;
		time_t max_time;

		DocumentShard(collection_id_t coll_id, shard_id_t s_id);
		~DocumentShard() = default;

		size_t get_memory_usage() const;
	};

	// 文档集合
	struct DocumentCollection
	{
		collection_id_t collection_id;
		std::string name;

		// 一共两个shard，active_shards[0]是当前活跃的分片，active_shards[1]是当前不活跃的分片
		std::array<std::shared_ptr<DocumentShard>, 2> active_shards;
		std::atomic<doc_id_t> next_doc_id;

		std::set<std::string> indexed_fields;
		std::shared_mutex mutex;

		// 集合Schema定义
		std::shared_ptr<CollectionSchema> schema;

		// 主键索引：primary_key -> doc_id映射
		std::shared_ptr<PrimaryKeyIndex> primary_index;

		DocumentCollection(collection_id_t id, const std::string& n);
		~DocumentCollection() = default;

		std::shared_ptr<DocumentShard> get_active_shard() {return active_shards[0];};
		std::shared_ptr<DocumentShard> get_inactive_shard() {return active_shards[1];};

		// Schema管理
		void set_schema(const CollectionSchema& schema_def);

		// 主键相关方法
		doc_id_t find_doc_id_by_primary_key(const PrimaryKeyValue& primary_key);

	public:
		// CRUD操作
		doc_id_t add_new_document(const document_t& document, time_t now_time);
		doc_id_t add_document(DocumentEntry& entry, doc_id_t doc_id, time_t now_time, bool is_new_doc);
		std::shared_ptr<document_t> get_document_json(doc_id_t doc_id, time_t now_time);
		std::shared_ptr<DocumentEntry> get_document_entry(doc_id_t doc_id, time_t now_time);
		void delete_document(const PrimaryKeyValue& primary_key, time_t now_time);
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
		std::shared_mutex manager_mutex;
	};
}
