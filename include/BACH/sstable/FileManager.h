#pragma once
#include <algorithm>
#include <condition_variable>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <queue>
#include <variant>
#include "BloomFilter.h"
#include "Compaction.h"
#include "BACH/file/FileWriter.h"
#include "BACH/utils/Options.h"
#include "BACH/sstable/DocumentSSTableParser.h"
#include "BACH/sstable/DocumentSSTableBuilder.h"
#include "BACH/sstable/Version.h"

namespace BACH
{
	// 前向声明
	class DocumentShard;
	struct DocumentEntry;

	// FieldValue 类型定义（支持多种字段类型）
	using FieldValue = std::variant<
		int32_t,         // FieldType::INT32
		int64_t,         // FieldType::INT64, TIMESTAMP
		double,          // FieldType::DOUBLE
		bool,            // FieldType::BOOL
		uint8_t,         // FieldType::UINT8
		std::string      // FieldType::STRING, ARRAY, BINARY
	>;
	class DB;

	class FileManager
	{
	public:
		FileManager() = delete;
		FileManager(const FileManager&) = delete;
		FileManager& operator=(const FileManager&) = delete;
		FileManager(DB* _db);
		~FileManager() = default;

		void AddCompaction(Compaction& compaction);
		VersionEdit* MergeSSTable(Compaction& compaction);
		VersionEdit* MergeMemtableWithLevel0(Compaction& compaction);
		idx_t GetFileID(
			collection_id_t collection_id, idx_t level);

	private:
		// 树归并辅助函数
		void merging_tree(std::vector<DocumentSSTableParser>& parsers, std::vector<int>& file_ids,
		                 std::vector<size_t>& parser_ids, time_t time);
		void merging_tree_with_shard(std::vector<DocumentSSTableParser>& parsers, std::vector<int>& file_ids,
		                           std::vector<size_t>& parser_ids, DocumentEntryParser* entry_parser,
		                           size_t shard_parser_idx, doc_id_t doc_id, time_t time);
		void copy_single_parser_tree(DocumentSSTableParser& parser, size_t parser_id, time_t time);
		void copy_single_parser_node(DocumentSSTableParser& parser, size_t parser_id, size_t parent_out_idx, time_t time);
		void find_lca(field_type_t field_id, size_t node_idx);
		static std::pair<bool, FieldValue> getNextFieldValue(DocumentSSTableParser& parser, field_type_t field_id,
		                                                     FieldType field_type, time_t time);
		static std::pair<bool, FieldValue> getSpecialPositionFieldValue(DocumentSSTableParser& parser, field_type_t field_id,
		                                                               field_value_pos_in_columnar_data_t pos,
		                                                               FieldType field_type, time_t time);

	private:
		// FieldValue 辅助函数
		static size_t getFieldValueSize(const FieldValue& val) {
			return std::visit([](auto&& value) -> size_t {
				using T = std::decay_t<decltype(value)>;
				if constexpr (std::is_same_v<T, std::string>) {
					return value.size();
				} else {
					return sizeof(T);
				}
			}, val);
		}
		static std::string serializeFieldValue(const FieldValue& val) {
			return std::visit([](auto&& value) -> std::string {
				using T = std::decay_t<decltype(value)>;

				if constexpr (std::is_same_v<T, std::string>) {
					// string 类型：直接返回（已经是字符串了）
					return value;
				} else {
					// 其他类型：使用 PutFixed 转换为二进制字符串
					std::string result;
					util::PutFixed(result, value);  // 将 value 的字节拷贝到 result 中
					return result;
				}
			}, val);
		}

	private:
		DB* db;
		std::mutex CompactionCVMutex;
		std::condition_variable CompactionCV;
		std::queue<Compaction> CompactionList;
		std::vector<      // collection_id，每个文档一个lsm树
			std::vector<  // level
			idx_t>> FileNumList;  // 每层的文件计数器
		std::mutex MergeMutex;  // 保护合并操作的互斥锁

		size_t sstable_size; // 用来记录当前的sstable的大小(粗略估计，只计算树结构和field value的值的大小，不加掩码大小)
		std::vector<std::vector<std::pair<bool, FieldValue>>> field_value_list;
		std::vector<std::vector<uint8_t>> columnar_data_correspond_parser_id_list;
		std::vector<std::vector<bool>> columnar_data_is_deleted;
		std::vector<field_value_pos_in_columnar_data_t> columnar_data_counts;
		std::vector<tree_structure_t> new_sstable_doc_tree_structure;
		std::vector<std::pair<field_type_t, field_value_pos_in_columnar_data_t>> new_sstable_doc_metadata;
		std::vector<uint16_t> fa_point_list;
		std::vector<uint16_t> prev_same_field_type_pos_in_json_pool;
		std::unordered_map<uint32_t, uint8_t> dp;
		std::vector<std::vector<uint8_t>> lca_list;
		std::vector<std::vector<bool>> null_mask_list; // null掩码列表
		std::shared_ptr<CollectionSchema> collection_schema;

		friend class DB;
	};
}
