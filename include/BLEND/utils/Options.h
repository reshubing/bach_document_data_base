#pragma once

#include <string>
#include "types.h"

namespace BLEND
{
#ifndef OPTION
#define OPTION

	struct Options
	{
		std::string STORAGE_DIR = "./output/db_storage";

		// 内存配置（双缓冲机制）
		size_t MEMTABLE_SIZE = 128 * 1024 * 1024;  // 单个memtable大小：128MB
		size_t MEMTABLE_COUNT = 8;                // 多缓冲：8个memtable，避免 compaction 延迟导致写反压

		// SSTable配置
		size_t SSTABLE_SIZE_LIMIT = 128 * 1024 * 1024;  // 单个SSTable大小限制：128MB
		size_t LEVEL_0_MAX_SSTABLES = 16;               // Level 0最多16个SSTable

		// Leveling配置（所有层都是严格 Leveling，包括 Level 0）
		size_t MAX_LEVEL = 7;                           // 最大层数
		size_t LEVEL_BASE_SSTABLE_COUNT = 16;           // 每层基数：Level L 最多16^(L+1)个SSTable
		size_t LEVEL_SIZE_MULTIPLIER = 16;              // 每层SSTable数量乘数

		// 单次 compaction 从被合并层（merge_file_list）最多选取的文件数上限。
		// 当某层积压远超阈值时，一次合并全部超标文件会导致 k 路归并 parser 过多、
		// 内存峰值和单次耗时爆炸，并长时间阻塞该 compaction 线程。故限制单次规模，
		// 剩余积压由后续 compaction 级联处理（ProgressVersion 每次合并完成都会重新
		// 调用 GetCompaction 检查同层是否仍超标）。注意：与 FILE_MERGE_NUM 无关，
		// FILE_MERGE_NUM 用于 doc_id 桶宽度对齐，切勿混用。
		size_t MAX_COMPACTION_FILES = 16;

		// 缓冲区配置
		size_t READ_BUFFER_SIZE = 1024 * 1024;
		size_t WRITE_BUFFER_SIZE = 1024 * 1024;
		size_t READ_DOCLIST_BUFFER_SIZE = 64 * 1024;      // 文档列表缓冲区大小
		size_t READ_DOC_OFFSET_BUFFER_SIZE = 64 * 1024;    // 文档偏移缓冲区大小
		size_t READ_DFS_BUFFER_SIZE = 128 * 1024;          // DFS数据缓冲区大小
		size_t READ_METADATA_BUFFER_SIZE = 128 * 1024;     // 元数据缓冲区大小
		size_t READ_FIELD_DATA_BUFFER_SIZE = 256 * 1024;   // 字段数据缓冲区大小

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
		size_t MEM_TABLE_MAX_SIZE = MEMTABLE_SIZE;  // 向后兼容
		size_t LEVEL_0_MAX_SIZE = SSTABLE_SIZE_LIMIT * LEVEL_0_MAX_SSTABLES;  // 向后兼容
		size_t LEVEL_SIZE_RITIO = LEVEL_SIZE_MULTIPLIER;  // 向后兼容
		size_t FILE_MERGE_NUM = 16;  // 向后兼容
		size_t MEMORY_MERGE_NUM = 8192;  // 向后兼容
	};
#endif // OPTION

}