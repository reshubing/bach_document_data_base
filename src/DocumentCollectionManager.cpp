#include "BACH/memory/DocumentCollectionManager.h"
#include <sstream>
#include <algorithm>
#include <regex>

namespace BACH
{
// DocumentShard实现
DocumentShard::DocumentShard(collection_id_t coll_id, shard_id_t s_id)
		: collection_id(coll_id), shard_id(s_id), memory_usage(0), immutable(false)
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

	// DocumentCollection实现
	DocumentCollection::DocumentCollection(collection_id_t id, const std::string& n)
		: collection_id(id), name(n), next_doc_id(1)
	{
		schema = nullptr;  // 默认无schema
		primary_index = std::make_shared<PrimaryKeyIndex>();
	}



	size_t PrimaryKeyIndex::get_memory_usage() const {
		size_t total = sizeof(PrimaryKeyIndex);

		if (key_to_doc_id) {
			// 跳表的内存估算（简化）
			total += key_to_doc_id->size() * (sizeof(std::pair<PrimaryKeyValue, doc_id_t>) + 32); // 32为跳表指针开销估算
		}

		return total;
	}

	std::shared_ptr<DocumentShard> DocumentCollection::get_or_create_shard(doc_id_t doc_id) {
		shard_id_t shard_id = get_shard_id(doc_id);

		std::unique_lock lock(mutex);
		auto it = active_shards.find(shard_id);
		if (it != active_shards.end()) {
			return it->second;
		}

		// 创建新分片
		auto shard = std::make_shared<DocumentShard>(collection_id, shard_id);
		active_shards[shard_id] = shard;
		return shard;
	}

	shard_id_t DocumentCollection::get_shard_id(doc_id_t doc_id) const {
		return (doc_id - 1) / Options::DOCS_PER_SHARD;
	}

	doc_id_t DocumentCollection::put_document(const document_t& document, time_t now_time) {
		// 解析文档，获取主键和压缩内容
		auto [primary_key, doc_value] = parse_doc_value(document);

		doc_id_t existing_id = find_doc_id_by_primary_key(primary_key);
		doc_id_t doc_id;
		if (existing_id != 0) {
			// 文档已存在，使用现有doc_id（更新操作）
			doc_id = existing_id;
		} else {
			// 新文档，生成新doc_id
			doc_id = next_doc_id++;
		}

		auto shard = get_or_create_shard(doc_id);

		std::unique_lock<std::shared_mutex> lock(shard->mutex);

		// 预计算pool_index
		idx_t predicted_pool_index = shard->doc_pool.size();

		idx_t prev_version = NONEINDEX;
		// 如果存在，则从doc_id2pool_index获取旧版本的pool_index，并且进行跳表更新
		if (existing_id != 0) {
			using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
			SkipListType::Accessor accessor(shard->doc_id2pool_index);
			// 使用find查找doc_id（因为比较器只看first部分）
			auto existing = accessor.find(std::make_pair(doc_id, 0));
			if (existing != accessor.end()) {
				// 找到匹配的doc_id，说明是版本更新
				prev_version = existing->second;
				accessor.erase(existing);
			}

			accessor.insert(std::make_pair(doc_id, predicted_pool_index));
		}
		// 如果不存在，prev_version保持NONEINDEX，且在跳表中插入
		else {
			accessor.insert(std::make_pair(doc_id, predicted_pool_index));
		}

		// 创建文档条目并设置版本关系
		DocumentEntry entry(doc_id, std::move(doc_value), now_time, prev_version);


		// 执行push_back操作
		shard->doc_pool.push_back(entry);

		// 如果是新增文档，添加映射
		if (existing_id == 0 && primary_index && primary_index->key_to_doc_id) {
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

	std::shared_ptr<document_t> DocumentCollection::get_document(doc_id_t doc_id, time_t now_time) {
		auto shard = get_or_create_shard(doc_id);
		std::shared_lock<std::shared_mutex> lock(shard->mutex);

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
				return std::make_shared<DocValue>(entry.content);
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
		auto shard = get_or_create_shard(doc_id);

		// 上写锁进行写操作
		std::unique_lock<std::shared_mutex> write_lock(shard->mutex);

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
				accessor.erase(existing);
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

		// 构建字段索引
		schema->field_index.clear();
		for (size_t i = 0; i < schema->fields.size(); ++i) {
			schema->field_index[schema->fields[i].name] = i;
		}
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

	// 解析JSON字符串，返回主键值和压缩的文档值
	std::pair<PrimaryKeyValue, DocValue> DocumentCollection::parse_doc_value(const std::string& json_str) {
		if (!schema) {
			throw std::runtime_error("Schema not set");
		}

		std::vector<std::string> pk_values;
		DocValue doc_val;
		size_t pos = 1; // 跳过{
		bool first = true;

		// 辅助lambda用于递归解析对象
		auto parse_object = [&](auto& self, size_t& p, bool is_root) -> std::string {
			std::string result;
			bool f = true;
			while (p < json_str.length()) {
				// 跳过空白
				while (p < json_str.length() && std::isspace(json_str[p])) p++;
				if (p >= json_str.length() || json_str[p] == '}') break;

				// 解析字段名
				if (json_str[p] != '"') throw std::runtime_error("Invalid JSON");
				p++; // 跳过"
				size_t start = p;
				while (p < json_str.length() && json_str[p] != '"') p++;
				std::string field_name = json_str.substr(start, p - start);
				p++; // 跳过"

				// 跳过:和空白
				while (p < json_str.length() && (std::isspace(json_str[p]) || json_str[p] == ':')) p++;

				// 解析值
				start = p;
				std::string value;
				if (json_str[p] == '{') {
					p++; // 跳过{
					value = "{" + self(self, p, false) + "}";
					if (p >= json_str.length() || json_str[p] != '}') throw std::runtime_error("Invalid JSON");
					p++; // 跳过}
				} else if (json_str[p] == '"') {
					p++;
					while (p < json_str.length() && json_str[p] != '"') {
						if (json_str[p] == '\\') p++;
						p++;
					}
					value = '"' + json_str.substr(start + 1, p - start - 1) + '"';
					p++; // 跳过"
				} else {
					while (p < json_str.length() && json_str[p] != ',' && json_str[p] != '}') p++;
					value = json_str.substr(start, p - start);
				}

				// 获取字段索引
				auto it = schema->field_index.find(field_name);
				if (it == schema->field_index.end()) continue;
				size_t index = it->second;

				// 如果是根级且是主键
				if (is_root && std::find(schema->primary_key_fields.begin(), schema->primary_key_fields.end(), field_name) != schema->primary_key_fields.end()) {
					pk_values.push_back(value);
				} else {
					// 非主键，添加到result
					if (!f) result += ",";
					result += std::to_string(index) + ":" + value;
					f = false;
				}

				// 跳过,
				if (p < json_str.length() && json_str[p] == ',') p++;
			}
			return result;
		};

		doc_val = parse_object(parse_object, pos, true);

		// 构造PrimaryKeyValue
		PrimaryKeyValue pk;
		if (pk_values.size() == 1) {
			pk = pk_values[0];
		} else {
			for (size_t i = 0; i < pk_values.size(); ++i) {
				if (i > 0) pk += "|";
				pk += pk_values[i];
			}
		}

		return {pk, doc_val};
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
