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

namespace BACH
{
	class DB;

	// 文档数据库内存管理器
	class MemoryManager
	{
	public:
		MemoryManager() = delete;
		MemoryManager(const MemoryManager&) = delete;
		MemoryManager& operator=(const MemoryManager&) = delete;
		MemoryManager(DB* _db);
		~MemoryManager() = default;

		// 集合管理
		collection_id_t AddCollection(const std::string& collection_name);

		// 文档CRUD操作
		doc_id_t PutDocument(collection_id_t collection_id, const document_t& document, time_t now_time);
		std::shared_ptr<document_t> GetDocument(collection_id_t collection_id, doc_id_t doc_id, time_t now_time);
		void DeleteDocument(collection_id_t collection_id, const PrimaryKeyValue& primary_key, time_t now_time);

		// 内存管理
		void check_memory_pressure();
		void flush_largest_shards(size_t target_memory_ratio = 30);
		void create_flush_shard(std::shared_ptr<DocumentShard> shard, collection_id_t collection_id);
		void flush_shard(std::shared_ptr<DocumentShard> shard, idx_t file_id);

	private:
		DocumentCollectionManager collection_manager;

		// 内存监控
		std::atomic<size_t> total_memory_usage;
		size_t memory_limit;

		DB* db;
	};
}