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
#include "BLEND/file/FileWriter.h"
#include "BLEND/utils/Options.h"
#include "BLEND/sstable/DocumentSSTableParser.h"
#include "BLEND/sstable/DocumentSSTableBuilder.h"
#include "BLEND/sstable/Version.h"

namespace BLEND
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

	// ShardPreorder：将内存中的 DocumentEntry 树预先展开成与 SSTable parser
	// 完全一致的「前序三元组数组」，再用与 merging_tree 相同的索引推进逻辑做归并，
	// 彻底替换脆弱的 DocumentEntryParser 栈导航。
	//   - dfs[i]      : 第 i 个前序节点的孩子数（叶子为 0）
	//   - fid[i]      : 第 i 个前序节点的 field_id
	//   - second[i]   : 非叶子节点内联的主键值（叶子未用）
	//   - is_null[i]  : 叶子节点是否为 null（非叶子恒为 0）
	//   - raw[i]      : 叶子节点的原始字符串值（null 为空）
	//   - index       : 当前游标，语义同 parser 的 now_doc_tree_structure_index
	struct ShardPreorder {
		std::vector<uint16_t> dfs;
		std::vector<field_type_t> fid;
		std::vector<uint32_t> second;
		std::vector<char> is_null;
		std::vector<std::string> raw;
		size_t index = 0;
	};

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
	void merging_tree(Compaction& compaction, std::vector<DocumentSSTableParser>& parsers, std::vector<int>& file_ids,
	                 std::vector<size_t>& parser_ids, time_t time);
	// shard_sps：该 doc 在 shard 内的完整版本链展开的前序数组（新→旧），
	// 每个版本一个归并源（source id = shard_base_idx + i），
	// file_id 按版本新旧区分（最新版本 = N，最旧 = 1，SSTable = -1），
	// 保证同 shard 多版本（首次落盘+更新 / 同 shard 连续更新）的中间值不丢失。
	void merging_tree_with_shard(Compaction& compaction, std::vector<DocumentSSTableParser>& parsers, std::vector<int>& file_ids,
	                           std::vector<size_t>& parser_ids, std::vector<ShardPreorder*>& shard_sps,
	                           size_t shard_base_idx, doc_id_t doc_id, time_t time);
		void find_lca(Compaction& compaction, field_type_t field_id, size_t node_idx);
		static std::pair<bool, FieldValue> getNextFieldValue(DocumentSSTableParser& parser, field_type_t field_id,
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
		std::mutex CompactionExecutionMutex;
		std::condition_variable CompactionCV;
		std::queue<Compaction> CompactionList;
		struct ActiveCompactionRange {
			uint64_t execution_id;
			collection_id_t collection_id;
			idx_t target_level;
			doc_id_t doc_id_b;
			doc_id_t doc_id_e;
		};
		std::vector<ActiveCompactionRange> ActiveCompactionRanges;
		std::vector<      // collection_id，每个文档一个lsm树
			std::vector<  // level
			idx_t>> FileNumList;  // 每层的文件计数器
		std::mutex FileNumListMutex;  // 仅保护 FileNumList 的互斥锁

		friend class DB;
	};
}
