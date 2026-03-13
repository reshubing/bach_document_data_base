#include <string>
#include <memory>
#include <math.h>
#include <vector>
#include <functional>
#include "BACH/utils/types.h"
#include "BACH/memory/DocumentCollectionManager.h"

#pragma once

namespace BACH
{
	using idx_t = uint32_t;
	using label_t = uint16_t;
#ifndef OPTION
#define OPTION
	struct Options
	{
		std::string STORAGE_DIR = "./output/db_storage";

		// 内存配置（双缓冲机制）
		size_t MEMTABLE_SIZE = 128 * 1024 * 1024;  // 单个memtable大小：128MB
		size_t MEMTABLE_COUNT = 2;                 // 双缓冲：2个memtable

		// SSTable配置
		size_t SSTABLE_SIZE_LIMIT = 128 * 1024 * 1024;  // 单个SSTable大小限制：128MB
		size_t LEVEL_0_MAX_SSTABLES = 16;               // Level 0最多16个SSTable

		// Leveling配置（所有层都是严格 Leveling，包括 Level 0）
		size_t MAX_LEVEL = 7;                           // 最大层数
		size_t LEVEL_BASE_SSTABLE_COUNT = 16;           // 每层基数：Level L 最多16^(L+1)个SSTable
		size_t LEVEL_SIZE_MULTIPLIER = 16;              // 每层SSTable数量乘数

		// 缓冲区配置
		size_t READ_BUFFER_SIZE = 1024 * 1024;
		size_t WRITE_BUFFER_SIZE = 1024 * 1024;

		// 并发配置
		size_t NUM_OF_COMPACTION_THREAD = 8;
		size_t QUERY_LIST_SIZE = 160;
		size_t MAX_FILE_READER_CACHE_SIZE = 0;
		size_t MAX_WORKER_THREAD = 16;

		// 布隆过滤器配置
		double FALSE_POSITIVE = 0.01;

		// 获取指定层最大SSTable数量
		// 所有层都是严格 Leveling（包括 Level 0）：Level L 最多 16^(L+1) 个 SSTable
		size_t GetMaxSSTableCountForLevel(size_t level) const {
			// Level 0: 16^(0+1) = 16
			// Level 1: 16^(1+1) = 256
			// Level 2: 16^(2+1) = 4096
			return static_cast<size_t>(LEVEL_BASE_SSTABLE_COUNT) *
			       (static_cast<size_t>(1) << (level * 4)); // 16 * 16^level = 16^(level+1)
		}

		// 兼容旧代码的常量
		size_t MEM_TABLE_MAX_SIZE = MEMTABLE_SIZE;
		size_t LEVEL_0_MAX_SIZE = SSTABLE_SIZE_LIMIT * LEVEL_0_MAX_SSTABLES;
		size_t LEVEL_SIZE_RITIO = LEVEL_SIZE_MULTIPLIER;
		size_t FILE_MERGE_NUM = 16;
		size_t MEMORY_MERGE_NUM = 8192;
	};
#else
	struct Options;
#endif
	class DB;
	class Transaction;
}

namespace bach
{
	using label_t = BACH::label_t;
	using doc_id_t = BACH::doc_id_t;
	using collection_id_t = BACH::collection_id_t;

	class Transaction;
	class DB
	{
	public:
		DB(std::shared_ptr<BACH::Options> _options);
		~DB();
		Transaction BeginTransaction();
		Transaction BeginReadOnlyTransaction();
		void AddCollection(std::string collection_name, BACH::CollectionSchema collection_schema);
	private:
		const std::unique_ptr<BACH::DB> db;
	};
	class Transaction
	{
	public:
		Transaction(std::unique_ptr<BACH::Transaction> _txn);
		~Transaction();
		doc_id_t AddDocument(collection_id_t collection_id);
		void PutDocument(collection_id_t collection_id, doc_id_t doc_id, std::string_view property);

	private:
		const std::unique_ptr<BACH::Transaction> txn;
	};
}