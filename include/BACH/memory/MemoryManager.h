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

		// 集合管理
		collection_id_t AddCollection(const std::string& collection_name, const CollectionSchema& collection_schema);

		// 文档CRUD操作
		doc_id_t PutDocument(collection_id_t collection_id, const document_t& document, time_t now_time);
		std::shared_ptr<document_t> GetDocument(collection_id_t collection_id, doc_id_t doc_id, time_t now_time);
		void DeleteDocument(collection_id_t collection_id, const PrimaryKeyValue& primary_key, time_t now_time);

		// 内存管理（双缓冲flush机制）
		void check_memory_pressure();
		void create_flush_shard(std::shared_ptr<DocumentShard> shard, collection_id_t collection_id);
		VersionEdit* flush_shard(std::shared_ptr<DocumentShard> shard, idx_t file_id);
		void flush_shard_with_level0_merge(std::shared_ptr<DocumentShard> shard, collection_id_t collection_id);

		// 切换active shard（双缓冲机制）
		void switch_active_shard(std::shared_ptr<DocumentCollection> collection);

	private:
		DocumentCollectionManager collection_manager;

		// 内存监控（双缓冲：两个128MB的memtable）
		std::atomic<size_t> total_memory_usage;
		size_t single_memtable_limit;  // 单个memtable大小限制：128MB
		size_t total_memory_limit;     // 总内存限制：4GB

		DB* db;

		// 检查并触发内存切换
		bool should_switch_shard(std::shared_ptr<DocumentShard> shard);
	};
}