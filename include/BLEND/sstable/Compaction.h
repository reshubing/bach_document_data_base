#pragma once

#include <vector>
#include <memory>
#include <variant>
#include <string>
#include "FileMetaData.h"

namespace BLEND
{
// FieldValue type definition (must be defined before Compaction)
using FieldValue = std::variant<
    int32_t,         // FieldType::INT32
    int64_t,         // FieldType::INT64, TIMESTAMP
    double,          // FieldType::DOUBLE
    bool,            // FieldType::BOOL
    uint8_t,         // FieldType::UINT8
    std::string      // FieldType::STRING, ARRAY, BINARY
>;

// Forward declarations
struct CollectionSchema;
struct DocumentShard;

struct Compaction
{
	// Runtime scheduling identity/range. These fields are not persisted; they
	// allow workers to run non-overlapping output ranges concurrently while
	// keeping overlapping ranges queued.
	uint64_t execution_id = 0;
	doc_id_t reserved_doc_id_b = MAXDOCID;
	doc_id_t reserved_doc_id_e = 0;
	label_t label_id;
	std::vector<FileMetaData*> original_file_list;  // 下层接收合并的文件列表
	std::vector<FileMetaData*> merge_file_list;     // 上一层要进行合并的文件列表， 如果Persistence不为null，则代表是内存表转sstable，那么merge_file_list为空
	idx_t target_level;
	time_t time;
	std::shared_ptr < DocumentShard > Persistence; // 不为null时候代表是内存表转MergeMemtableWithLevel0，执行flush_shard；为null时候代表是文件归并，执行MergeSSTable

	size_t sstable_size; // 用来记录当前的sstable的大小(粗略估计，只计算树结构和field value的值的大小，不加掩码大小)
	std::vector<std::vector<std::pair<bool, FieldValue>>> field_value_list;
	// A large level compaction can have more than 255 source parsers when
	// overlapping files from the next level are included.  Parser ids are
	// indexes, not bytes; uint8_t silently wrapped and associated values with
	// the wrong source in large SSTables.
	std::vector<std::vector<uint32_t>> columnar_data_correspond_parser_id_list;
	std::vector<std::vector<bool>> columnar_data_is_deleted;
	std::vector<field_value_pos_in_columnar_data_t> columnar_data_counts;
	std::vector<tree_structure_t> new_sstable_doc_tree_structure;
	std::vector<std::pair<field_type_t, field_value_pos_in_columnar_data_t>> new_sstable_doc_metadata;
	// These are indexes into the complete (potentially multi-million node)
	// tree being assembled for one SSTable.  They must not use uint16_t:
	// large SSTables otherwise wrap parent/node indexes at 65535 and generate
	// incorrect LCA masks while the first small SSTables appear correct.
	std::vector<size_t> fa_point_list;
	std::vector<size_t> prev_same_field_type_pos_in_json_pool;
	std::unordered_map<uint64_t, uint8_t> dp;
	std::vector<std::vector<uint8_t>> lca_list;
	std::vector<std::vector<bool>> null_mask_list; // null掩码列表
	std::shared_ptr<CollectionSchema> collection_schema;
};
}
