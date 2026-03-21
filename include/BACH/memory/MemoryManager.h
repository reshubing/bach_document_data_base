#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <unordered_map>
#include <shared_mutex>
#include <vector>
#include <utility>
#include "BACH/utils/types.h"
#include "BACH/file/FileWriter.h"
#include "DocumentCollectionManager.h"
#include "BACH/sstable/Compaction.h"
#include "BACH/sstable/Version.h"

namespace BACH
{
	class DB;

	// 文档数据库内存管理器（双缓冲机制）
	class MemoryManager
	{
	public:
		MemoryManager() = delete;
		MemoryManager(const MemoryManager&) = delete;
		MemoryManager& operator=(const MemoryManager&) = delete;
		MemoryManager(DB* _db);
		~MemoryManager() = default;

		// 集合管理 - 使用 DB 的 collection_manager
		collection_id_t AddCollection(const std::string& collection_name, const CollectionSchema& collection_schema);

		bool should_switch_shard(std::shared_ptr<DocumentShard> shard);
		bool switch_active_shard(std::shared_ptr<DocumentCollection> collection);

		// 文档CRUD操作
		doc_id_t PutDocument(collection_id_t collection_id, const document_t& document, time_t now_time);
		std::shared_ptr<document_t> GetDocument(collection_id_t collection_id, doc_id_t doc_id, time_t now_time);
		void DeleteDocument(collection_id_t collection_id, const PrimaryKeyValue& primary_key, time_t now_time);

		// flush相关
			bool flush_shard_with_level0_merge(std::shared_ptr<DocumentShard> shard, collection_id_t collection_id);

	private:
		// 单个memtable大小限制：128MB
		size_t single_memtable_limit;

		DB* db;
	};
}
