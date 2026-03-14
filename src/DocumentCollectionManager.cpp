#include "BACH/memory/DocumentCollectionManager.h"
#include <sstream>
#include <algorithm>
#include <regex>

namespace BACH
{
	// DocumentShard实现
	DocumentShard::DocumentShard(collection_id_t coll_id, shard_id_t s_id)
			: collection_id(coll_id), shard_id(s_id), memory_usage(0), immutable(false), max_time(0)
	{
		doc_id2pool_index = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>::createInstance();
	}

	size_t DocumentShard::get_memory_usage() const {
		size_t total = 0;
		// 计算doc_pool内存使用
		size_t pool_size = doc_pool.size();
		total += pool_size * sizeof(DocumentEntry);
		for (size_t i = 0; i < pool_size; ++i) {
			total += doc_pool[i].content.size();
		}
		// 计算跳表索引内存使用（简化估算）
		if (doc_id2pool_index) {
			total += doc_id2pool_index->size() * (sizeof(std::pair<doc_id_t, idx_t>) + 16); // 跳表开销
		}
		return total;
	}

	DocumentEntry* DocumentShard::get_entry(doc_id_t doc_id) {
		// 使用跳表查找文档
		using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
		typename SkipListType::Accessor accessor(doc_id2pool_index);
		auto it = accessor.find(std::make_pair(doc_id, 0));
		if (it != accessor.end()) {
			return &doc_pool[it->second];
		}
		return nullptr;
	}

	DocumentEntryParser* ShardParser::get_entry_parser(doc_id_t doc_id) {
		// Check if accessor and shard are valid
		if (!accessor || !shard) {
			return nullptr;
		}

		// Check if current iterator is valid and pointing to the right doc_id
		if (current_it != accessor->end() && current_it->first == doc_id) {
			// Validate the pool index is within bounds
			if (current_it->second >= shard->doc_pool.size()) {
				return nullptr;
			}
			return new DocumentEntryParser(&shard->doc_pool[current_it->second], schema);
		}

		// 使用跳表查找文档
		DocumentEntry* entry = shard->get_entry(doc_id);
		if (entry == nullptr) {
			return nullptr;
		}
		return new DocumentEntryParser(entry, schema);
	}

	// DocumentCollection实现
	DocumentCollection::DocumentCollection(collection_id_t id, const std::string& n)
		: collection_id(id), name(n), next_doc_id(1)
	{
		schema = nullptr;  // 默认无schema
		primary_index = std::make_shared<PrimaryKeyIndex>();
		// 初始化两个shard
		active_shards[0] = std::make_shared<DocumentShard>(id, 0);
		active_shards[1] = std::make_shared<DocumentShard>(id, 1);
	}



	size_t PrimaryKeyIndex::get_memory_usage() const {
		size_t total = sizeof(PrimaryKeyIndex);

		if (key_to_doc_id) {
			// 跳表的内存估算（简化）
			total += key_to_doc_id->size() * (sizeof(std::pair<PrimaryKeyValue, doc_id_t>) + 32); // 32为跳表指针开销估算
		}

		return total;
	}

	doc_id_t DocumentCollection::add_new_document(const document_t& document, time_t now_time) {
		// 创建文档条目并解析JSON
		DocumentEntry entry(0, document, now_time);
		PrimaryKeyValue primary_key = entry.parse_doc_value(document, schema.get());

		doc_id_t existing_id = find_doc_id_by_primary_key(primary_key);
		doc_id_t doc_id;
		if (existing_id != 0) {
			// 文档已存在，使用现有doc_id（更新操作）
			doc_id = existing_id;
		} else {
			// 新文档，生成新doc_id
			doc_id = next_doc_id++;
		}

		// 设置文档ID
		entry.doc_id = doc_id;

		add_document(entry, doc_id, now_time, (existing_id == 0), primary_key);

		return doc_id;
	}

	// is_new_doc为true表示是新文档，false表示是更新文档
	doc_id_t DocumentCollection::add_document(DocumentEntry& entry, doc_id_t doc_id, time_t now_time, bool is_new_doc, const PrimaryKeyValue& primary_key) {
		auto shard = get_active_shard();

		if (now_time > shard->max_time) {
			shard->max_time = now_time;
		}

		shard->doc_id_b = std::min(shard->doc_id_b, doc_id);
		shard->doc_id_e = std::max(shard->doc_id_e, doc_id);

		// 预计算pool_index
		idx_t predicted_pool_index = shard->doc_pool.size();

		idx_t prev_version = NONEINDEX;
		// 使用跳表更新doc_id2pool_index
		{
			using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
			SkipListType::Accessor accessor(shard->doc_id2pool_index);
			// 使用find查找doc_id（因为比较器只看first部分）
			auto existing = accessor.find(std::make_pair(doc_id, 0));
			if (existing != accessor.end()) {
				// 找到匹配的doc_id，说明是版本更新
				prev_version = existing->second;
				// erase需要key值，而不是iterator
				accessor.erase(std::make_pair(doc_id, existing->second));
			}

			accessor.insert(std::make_pair(doc_id, predicted_pool_index));
		}

		// 设置版本关系
		entry.prev_version = prev_version;


		// 执行push_back操作
		shard->doc_pool.push_back(entry);

		// 如果是新增文档，添加映射
		if (is_new_doc && primary_index && primary_index->key_to_doc_id) {
			using SkipListType = folly::ConcurrentSkipList<std::pair<PrimaryKeyValue, doc_id_t>, PrimaryKeyComparator>;
			SkipListType::Accessor accessor(primary_index->key_to_doc_id);
			accessor.insert(std::make_pair(primary_key, doc_id));

			// 更新统计信息
			primary_index->total_entries++;
		}

		// 更新内存使用量
		shard->memory_usage = shard->get_memory_usage();

		return doc_id;
	}

	// 这里分成两个函数，get_document_json和get_document_tree_structure，一个是以json串的形式给出，一个是把json串和树结构都给出来
	std::shared_ptr<document_t> DocumentCollection::get_document_json(doc_id_t doc_id, time_t now_time) {
		// 1. 从内存中查询
		auto shard = get_active_shard();

		// 直接从跳表查找文档位置
		using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
		SkipListType::Accessor accessor(shard->doc_id2pool_index);
		// 使用find查找doc_id（因为比较器只看first部分）
		auto it = accessor.find(std::make_pair(doc_id, 0));
		if (it == accessor.end()) {
			return nullptr; // 文档不存在
		}

		idx_t current_index = it->second;

		// 遍历版本链找到合适的版本
		while (current_index != NONEINDEX) {
			const DocumentEntry& entry = shard->doc_pool[current_index];
			if (entry.timestamp <= now_time) {
				if (entry.deleted) {
					return nullptr; // 已删除
				}
				return std::make_shared<document_t>(entry.content);
			}
			current_index = entry.prev_version;
		}

		return nullptr; // 没有合适的版本
	}

	std::shared_ptr<DocumentEntry> DocumentCollection::get_document_entry(doc_id_t doc_id, time_t now_time) {
		auto shard = get_active_shard();

		// 直接从跳表查找文档位置
		using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
		SkipListType::Accessor accessor(shard->doc_id2pool_index);
		// 使用find查找doc_id（因为比较器只看first部分）
		auto it = accessor.find(std::make_pair(doc_id, 0));
		if (it == accessor.end()) {
			return nullptr; // 文档不存在
		}

		idx_t current_index = it->second;

		// 遍历版本链找到合适的版本
		while (current_index != NONEINDEX) {
			const DocumentEntry& entry = shard->doc_pool[current_index];
			if (entry.timestamp <= now_time) {
				if (entry.deleted) {
					return nullptr; // 已删除
				}
				return std::make_shared<DocumentEntry>(entry);
			}
			current_index = entry.prev_version;
		}

		return nullptr; // 没有合适的版本
	}

	void DocumentCollection::delete_document(const PrimaryKeyValue& primary_key, time_t now_time) {
		doc_id_t doc_id = find_doc_id_by_primary_key(primary_key);
		if (doc_id == 0) {
			throw std::runtime_error("Document with primary key not found");
		}
		auto shard = get_active_shard();

		// 预计算pool_index
		idx_t predicted_pool_index = shard->doc_pool.size();

		idx_t prev_version = NONEINDEX;
		// 更新doc_id2pool_index跳表
		{
			using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
			SkipListType::Accessor accessor(shard->doc_id2pool_index);

			// 先查找是否已存在，如果存在则删除旧条目
			auto existing = accessor.find(std::make_pair(doc_id, 0));
			if (existing != accessor.end()) {
				prev_version = existing->second;
				// erase需要key值，而不是iterator
				accessor.erase(std::make_pair(doc_id, existing->second));
			}

			// 插入新条目
			accessor.insert(std::make_pair(doc_id, predicted_pool_index));
		}

		// 创建删除条目并设置版本关系
		DocumentEntry entry(doc_id, "", now_time, prev_version);
		entry.deleted = true;
		// 执行push_back操作
		shard->doc_pool.push_back(entry);

		// 更新内存使用量
		shard->memory_usage = shard->get_memory_usage();
	}

	// 设置集合Schema
	void DocumentCollection::set_schema(const CollectionSchema& schema_def) {
		std::unique_lock lock(mutex);
		schema = std::make_shared<CollectionSchema>(schema_def);
	}

	// 通过主键查找doc_id
	doc_id_t DocumentCollection::find_doc_id_by_primary_key(const PrimaryKeyValue& primary_key) {
		if (!primary_index || !primary_index->key_to_doc_id) return 0;

		// 直接查跳表
		using SkipListType = folly::ConcurrentSkipList<std::pair<PrimaryKeyValue, doc_id_t>, PrimaryKeyComparator>;
		SkipListType::Accessor accessor(primary_index->key_to_doc_id);

		// 先尝试直接find，看是否能找到（因为比较器只看first部分）
		auto it = accessor.find(std::make_pair(primary_key, 0));
		if (it != accessor.end()) {
			// 找到了匹配的主键
			return it->second;
		}
		return 0;
	}


	// DocumentCollectionManager实现
	DocumentCollectionManager::DocumentCollectionManager() : next_collection_id(1) {}

	collection_id_t DocumentCollectionManager::add_collection(const std::string& collection_name, const CollectionSchema& schema) {
		std::unique_lock lock(manager_mutex);
		auto it = collection_name_to_id.find(collection_name);
		if (it != collection_name_to_id.end()) {
			throw std::runtime_error("Collection already exists");
		}

		collection_id_t new_id = next_collection_id++;
		auto collection = std::make_shared<DocumentCollection>(new_id, collection_name);
		collection->set_schema(schema);
		collections[new_id] = collection;
		collection_name_to_id[collection_name] = new_id;
		return new_id;
	}

	void DocumentCollectionManager::update_collection(const std::string& collection_name, const CollectionSchema& schema) {
		std::unique_lock lock(manager_mutex);
		auto it = collection_name_to_id.find(collection_name);
		if (it == collection_name_to_id.end()) {
			throw std::runtime_error("Collection does not exist");
		}

		auto collection = collections[it->second];
		collection->set_schema(schema);
	}


	std::shared_ptr<DocumentCollection> DocumentCollectionManager::get_collection(collection_id_t collection_id) {
		std::shared_lock lock(manager_mutex);
		auto it = collections.find(collection_id);
		return (it != collections.end()) ? it->second : nullptr;
	}

	std::shared_ptr<DocumentCollection> DocumentCollectionManager::get_collection(const std::string& collection_name) {
		std::shared_lock lock(manager_mutex);
		auto it = collection_name_to_id.find(collection_name);
		if (it != collection_name_to_id.end()) {
			return get_collection(it->second);
		}
		return nullptr;
	}

	std::vector<std::shared_ptr<DocumentCollection>> DocumentCollectionManager::get_all_collections() {
		std::shared_lock lock(manager_mutex);
		std::vector<std::shared_ptr<DocumentCollection>> result;
		for (const auto& pair : collections) {
			result.push_back(pair.second);
		}
		return result;
	}
}
