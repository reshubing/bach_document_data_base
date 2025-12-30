#pragma once

#include <vector>
#include "FileMetaData.h"
#include "BACH/memory/DocumentShard.h"

namespace BACH
{
	struct Compaction
	{
		label_t label_id;
		std::vector<FileMetaData*> file_list;
		idx_t target_level;
		doc_id_t doc_id_b;
		doc_id_t doc_id_e;
		doc_id_t doc_count;
		idx_t file_id;
		time_t time;
		std::shared_ptr < DocumentShard > Persistence; // 不为null时候代表是内存表转sstable，执行flush_shard；为null时候代表是文件归并，执行MergeSSTable
	};
}