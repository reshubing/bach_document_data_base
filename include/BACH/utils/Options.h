#pragma once

#include <string>
#include "types.h"

namespace BACH
{
#ifndef OPTION
#define OPTION

	struct Options
	{
		std::string STORAGE_DIR = "./output/db_storage";
		enum class MergingStrategy
		{
			LEVELING,
			TIERING,
			ELASTIC
		}
		MERGING_STRATEGY = MergingStrategy::ELASTIC;
		size_t MEM_TABLE_MAX_SIZE = 1 * 1024 * 1024;
		size_t LEVEL_0_MAX_SIZE = 512 * 1024 * 1024;
		size_t VERTEX_PROPERTY_MAX_SIZE = 512 * 1024 * 1024;
		vertex_t MEMORY_MERGE_NUM = 8192;
		vertex_t FILE_MERGE_NUM = 16;
		size_t READ_BUFFER_SIZE = 1024 * 1024;
		size_t WRITE_BUFFER_SIZE = 1024 * 1024;
		size_t READ_DOCLIST_BUFFER_SIZE = 64 * 1024;      // 文档列表缓冲区大小
		size_t READ_DOC_OFFSET_BUFFER_SIZE = 64 * 1024;    // 文档偏移缓冲区大小
		size_t READ_CSR_BUFFER_SIZE = 128 * 1024;          // CSR数据缓冲区大小
		size_t READ_METADATA_BUFFER_SIZE = 128 * 1024;     // 元数据缓冲区大小
		size_t READ_FIELD_DATA_BUFFER_SIZE = 256 * 1024;   // 字段数据缓冲区大小
		size_t NUM_OF_COMPACTION_THREAD = 8;
		size_t QUERY_LIST_SIZE = 160;
		size_t MAX_FILE_READER_CACHE_SIZE = 0;
		size_t MAX_WORKER_THREAD = 16;
		double FALSE_POSITIVE = 0.01;
		size_t MAX_LEVEL = 5;
		size_t LEVEL_SIZE_RITIO = 10;

		// 文档数据库常量
		static const size_t DOCS_PER_SHARD = 5000;                    // 每个分片文档数
		static const size_t SHARD_SOFT_MEMORY_LIMIT = 900 * 1024;     // 分片软内存限制(900KB)
		static const size_t SHARD_HARD_MEMORY_LIMIT = 2 * 1024 * 1024; // 分片硬内存限制(2MB)


	};
#endif // OPTION

}