#include "BLEND/memory/DocumentCollectionManager.h"
#include <sstream>
#include <algorithm>
#include <regex>

namespace BLEND
{
	// DocumentShard实现
	DocumentShard::DocumentShard(collection_id_t coll_id, shard_id_t s_id)
			: collection_id(coll_id), shard_id(s_id), memory_usage(0), immutable(false), max_time(0)
	{
		doc_id2pool_index = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>::createInstance();
	}

	DocumentEntry* DocumentShard::get_entry(doc_id_t doc_id) {
		// Hold mutex while accessing doc_pool to prevent race with concurrent writes
		std::shared_lock<wp_shared_mutex> lock(mutex);
		// 使用跳表查找文档
		using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
		typename SkipListType::Accessor accessor(doc_id2pool_index);
		auto it = accessor.find(std::make_pair(doc_id, 0));
		if (it != accessor.end()) {
			if (it->second >= doc_pool.size()) {
				return nullptr;
			}
			return &doc_pool[it->second];
		}
		return nullptr;
	}

	DocumentEntry* DocumentShard::get_entry_unsafe(doc_id_t doc_id) {
		// 调用者必须持有 mutex（shared 或 exclusive）。
		// ConcurrentArray 桶式分配保证 push_back 不移动已有元素，
		// 且锁保证了 skiplist 与 doc_pool 的一致性不会被并发写入破坏。
		using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
		typename SkipListType::Accessor accessor(doc_id2pool_index);
		auto it = accessor.find(std::make_pair(doc_id, 0));
		if (it != accessor.end()) {
			if (it->second >= doc_pool.size()) {
				return nullptr;
			}
			return &doc_pool[it->second];
		}
		return nullptr;
	}

	DocumentEntryParser* ShardParser::get_entry_parser(doc_id_t doc_id) {
		// Check if accessor and shard are valid
		if (!accessor || !shard) {
			return nullptr;
		}

		// Hold the shard mutex for the entire operation to avoid race conditions
		std::shared_lock<wp_shared_mutex> lock(shard->mutex);

		// Check if current iterator is valid and pointing to the right doc_id
		if (current_it != accessor->end() && current_it->first == doc_id) {
			// Validate the pool index is within bounds
			if (current_it->second >= shard->doc_pool.size()) {
				return nullptr;
			}
			owned_entry = std::make_shared<DocumentEntry>(shard->doc_pool[current_it->second]);
			return new DocumentEntryParser(owned_entry.get(), schema);
		}

		// 使用跳表查找文档
		using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
		typename SkipListType::Accessor entry_accessor(shard->doc_id2pool_index);
		auto it = entry_accessor.find(std::make_pair(doc_id, 0));
		if (it == entry_accessor.end()) {
			return nullptr;
		}
		if (it->second >= shard->doc_pool.size()) {
			return nullptr;
		}
		// Make a copy while still holding the lock
		owned_entry = std::make_shared<DocumentEntry>(shard->doc_pool[it->second]);
		return new DocumentEntryParser(owned_entry.get(), schema);
	}

	// DocumentCollection实现
	DocumentCollection::DocumentCollection(collection_id_t id, const std::string& n)
		: collection_id(id), name(n), next_doc_id(1)
	{
		schema = nullptr;  // 默认无schema
		primary_index = std::make_shared<PrimaryKeyIndex>();
		// 初始化一个active shard（原子句柄，release 存储）
		active_shard.store(std::make_shared<DocumentShard>(id, 0), std::memory_order_release);
	}

	doc_id_t DocumentCollection::add_new_document(const document_t& document, time_t now_time) {
		// 创建文档条目并解析JSON
		DocumentEntry entry(0, document, now_time);
		PrimaryKeyValue primary_key = entry.parse_doc_value(document, schema.get());

		// Keyless collections (no primary-key fields declared) assign doc_id in
		// insertion order. Without this branch every document parses to the same
		// empty primary key and would be treated as an update of the first one.
		// Updates for such collections must be addressed by doc_id rather than by
		// a business key; see the synthetic a.b.c1..c10 workload.
		if (!schema || schema->primary_key_fields.empty()) {
			doc_id_t doc_id = next_doc_id++;
			entry.doc_id = doc_id;
			add_document(entry, doc_id, now_time, true, primary_key);
			return doc_id;
		}

		// P0-A: 按主键分桶加锁，使 "查主键→分配 doc_id→add_document 写索引" 对
		// 同一主键原子完成。调用方（PutDocument）持有的是 collection->mutex 的
		// shared_lock，允许多写线程并发进入本函数；若不加此桶锁，并发写同一主键
		// 会各自分配不同 doc_id 造成重复文档。锁序 collection→pk_stripe→shard。
		std::lock_guard<std::mutex> pk_guard(pk_stripe_for(primary_key));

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
	// 不再要求 caller 持 collection->mutex：改用 retry 循环处理 shard 被切走的竞态。
	// 持 collection->mutex(rdlock) 时等 shard->mutex(wrlock) 会被 query 的
	// shard->mutex(rdlock) 阻塞，而 collection->mutex(rdlock) 又阻止 flush
	// 获取 wrlock → glibc 在 pending writer 时阻塞所有新 reader → 全局死锁。
	doc_id_t DocumentCollection::add_document(DocumentEntry& entry, doc_id_t doc_id, time_t now_time, bool is_new_doc, const PrimaryKeyValue& primary_key) {
		while (true) {
			auto shard = active_shard.load(std::memory_order_acquire);
			std::unique_lock<wp_shared_mutex> shard_lock(shard->mutex);
			if (shard->immutable) continue;  // shard 已被切走，用新 active shard 重试

		// 更新时间戳范围
		if (now_time > shard->max_time) {
			shard->max_time = now_time;
		}
		if (now_time < shard->min_time) {
			shard->min_time = now_time;
		}

		shard->doc_id_b = std::min(shard->doc_id_b, doc_id);
		shard->doc_id_e = std::max(shard->doc_id_e, doc_id);
		if (!is_new_doc) {
			// 更新版本（树带 null 洞）：flush 时需要与 L0 基线归并回填
			shard->has_update_versions = true;
		}

		// 先查找prev_version
		idx_t prev_version = NONEINDEX;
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
		}

		// 设置版本关系
		entry.prev_version = prev_version;

		// Sort the json_tree BEFORE pushing to ensure entry is complete before visible
		entry.sort_json_tree();
		if (DocumentEntry::partial_column_updates_enabled()) entry.freeze_content();

		// 先执行push_back操作，获取实际的pool_index
		idx_t actual_pool_index = shard->doc_pool.push_back(entry);

		// 然后更新doc_id2pool_index跳表，使用实际的pool_index
		{
			using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
			SkipListType::Accessor accessor(shard->doc_id2pool_index);
			accessor.insert(std::make_pair(doc_id, actual_pool_index));
		}

		// 如果是新增文档，添加映射。无主键集合（primary_key_fields 为空）
		// 不写主键索引：其身份是内部 doc_id，插入顺序即分配顺序。
		if (is_new_doc && schema && !schema->primary_key_fields.empty() &&
			primary_index && primary_index->key_to_doc_id) {
			using SkipListType = folly::ConcurrentSkipList<std::pair<PrimaryKeyValue, doc_id_t>, PrimaryKeyComparator>;
			SkipListType::Accessor accessor(primary_index->key_to_doc_id);
			accessor.insert(std::make_pair(primary_key, doc_id));

			// 更新统计信息
			primary_index->total_entries++;
		}

		// 更新内存使用量 - 包括所有DocumentEntry数据结构
		{
			size_t entry_memory = 0;

			entry_memory += entry.local_content().length();
			entry_memory += entry.inherited_values.size() * sizeof(DocumentEntry::LeafSlice);

			// 2. json_tree结构 (vector<vector<uint16_t>>)
			for (const auto& children : entry.json_tree) {
				entry_memory += children.size() * sizeof(uint16_t);
			}

			// 3. json_field_pool (vector<TreePointEntry>, 每个TreePointEntry约6字节)
			entry_memory += entry.json_field_pool.size() * sizeof(TreePointEntry);

			// 4. positions_by_field_id (vector<vector<size_t>>)
			for (const auto& positions : entry.positions_by_field_id) {
				entry_memory += positions.size() * sizeof(size_t);
			}

			// 5. pre向量 (vector<uint16_t>)
			entry_memory += entry.pre.size() * sizeof(uint16_t);

			// 6. 基本字段 (doc_id, timestamp, deleted, prev_version)
			entry_memory += sizeof(doc_id_t) + sizeof(time_t) + sizeof(bool) + sizeof(idx_t);

			// 原子更新内存使用量
			shard->memory_usage += entry_memory;
		}

		return doc_id;
	}
	}  // end while + function，get_document_json和get_document_tree_structure，一个是以json串的形式给出，一个是把json串和树结构都给出来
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

		// P1-C: 读 doc_pool 前持 shard 读锁，与写侧 add_document 的 unique_lock 互斥，
		// 避免 ConcurrentArray 扩容（push_back 分配新桶）与无锁读并发导致的 data race。
		std::shared_lock<wp_shared_mutex> shard_lock(shard->mutex);
		if (current_index >= shard->doc_pool.size()) {
			return nullptr;
		}

		// 遍历版本链找到合适的版本
		while (current_index != NONEINDEX) {
			const DocumentEntry& entry = shard->doc_pool[current_index];
			if (entry.timestamp <= now_time) {
				if (entry.deleted) {
					return nullptr; // 已删除
				}
				return std::make_shared<document_t>(entry.content);
			}
			// 覆盖层版本的未改动叶值不在本层 content 中，数据已完整通过 get_document_entry 读取。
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

		// P1-C: 读 doc_pool 前持 shard 读锁，与写侧 add_document 的 unique_lock 互斥，
		// 避免 ConcurrentArray 扩容（push_back 分配新桶）与无锁读并发导致的 data race。
		std::shared_lock<wp_shared_mutex> shard_lock(shard->mutex);
		if (current_index >= shard->doc_pool.size()) {
			return nullptr;
		}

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

	std::shared_ptr<DocumentEntry> DocumentCollection::get_newest_memory_entry(doc_id_t doc_id, time_t now_time) {
		auto shard = get_active_shard();

		using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
		SkipListType::Accessor accessor(shard->doc_id2pool_index);
		auto it = accessor.find(std::make_pair(doc_id, 0));
		if (it == accessor.end()) {
			return nullptr; // 内存中不存在该 doc
		}

		idx_t current_index = it->second;

		// P1-C: 读 doc_pool 前持 shard 读锁，与写侧 add_document 的 unique_lock 互斥，
		// 避免 ConcurrentArray 扩容（push_back 分配新桶）与无锁读并发导致的 data race。
		std::shared_lock<wp_shared_mutex> shard_lock(shard->mutex);
		if (current_index >= shard->doc_pool.size()) {
			return nullptr;
		}
		// 遍历版本链，返回第一个 timestamp <= now_time 的版本（含删除标记版本）
		while (current_index != NONEINDEX) {
			const DocumentEntry& entry = shard->doc_pool[current_index];
			if (entry.timestamp <= now_time) {
				return std::make_shared<DocumentEntry>(entry);
			}
			current_index = entry.prev_version;
		}
		return nullptr; // 没有满足时间条件的版本
	}

	void DocumentCollection::delete_document(const PrimaryKeyValue& primary_key, time_t now_time) {
		doc_id_t doc_id = find_doc_id_by_primary_key(primary_key);
		if (doc_id == 0) {
			throw std::runtime_error("Document with primary key not found");
		}
		delete_document_by_doc_id(doc_id, now_time);
	}

	void DocumentCollection::delete_document_by_doc_id(doc_id_t doc_id, time_t now_time) {
		// 不再持 collection->mutex：与 add_document 同理，避免 collection→shard 嵌套锁死锁。
		// retry 循环处理 shard 被切走的竞态：immutable 则换新 shard 重试。
		while (true) {
			auto shard = get_active_shard();
			std::unique_lock<wp_shared_mutex> shard_lock(shard->mutex);
			if (shard->immutable) continue;

		// 更新时间戳范围
		if (now_time > shard->max_time) {
			shard->max_time = now_time;
		}
		if (now_time < shard->min_time) {
			shard->min_time = now_time;
		}
		// 更新 doc_id 范围，保证 flush 时该墓碑落入正确的桶/文件
		shard->doc_id_b = std::min(shard->doc_id_b, doc_id);
		shard->doc_id_e = std::max(shard->doc_id_e, doc_id);

		// 查找 prev_version 并更新跳表
		idx_t prev_version = NONEINDEX;
		{
			using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
			SkipListType::Accessor accessor(shard->doc_id2pool_index);
			auto existing = accessor.find(std::make_pair(doc_id, 0));
			if (existing != accessor.end()) {
				prev_version = existing->second;
				accessor.erase(std::make_pair(doc_id, existing->second));
			}
		}

		// 创建删除标记（墓碑）版本并设置版本链
		DocumentEntry entry(doc_id, "", now_time, prev_version);
		entry.deleted = true;
		idx_t actual_pool_index = shard->doc_pool.push_back(entry);

		{
			using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
			SkipListType::Accessor accessor(shard->doc_id2pool_index);
			accessor.insert(std::make_pair(doc_id, actual_pool_index));
		}

		// 墓碑本身几乎不占内容内存，仅记基本字段大小
		shard->memory_usage += sizeof(doc_id_t) + sizeof(time_t) + sizeof(bool) + sizeof(idx_t);
		return;
	}
	}  // end while + function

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
