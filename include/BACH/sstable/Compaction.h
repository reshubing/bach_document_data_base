#pragma once

#include <vector>
#include <memory>
#include "FileMetaData.h"

namespace BACH
{
struct DocumentShard; // Forward declaration
class Version;

struct Compaction
{
	label_t label_id;
	std::vector<FileMetaData*> original_file_list;  // 下层接收合并的文件列表
	std::vector<FileMetaData*> merge_file_list;     // 上一层要进行合并的文件列表， 如果Persistence不为null，则代表是内存表转sstable，那么merge_file_list为空
	idx_t target_level;
	time_t time;
	std::shared_ptr < DocumentShard > Persistence; // 不为null时候代表是内存表转MergeMemtableWithLevel0，执行flush_shard；为null时候代表是文件归并，执行MergeSSTable
	Version* source_version = nullptr; // 持有生成该 compaction 的 Version，保证 FileMetaData* 在后台 merge 期间有效
};
	}
