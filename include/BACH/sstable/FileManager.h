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

	// ==================== ShardParser 适配器 ====================
	// 将DocumentEntry适配为类似DocumentSSTableParser的接口
	// 用于在归并时让Shard参与树归并
	class ShardParser
	{
	private:
		DocumentEntry* entry;
		std::shared_ptr<CollectionSchema> schema;
		size_t tree_index = 0;

		// 树结构遍历状态
		struct TreeNodeState {
			size_t child_count;
			size_t current_child = 0;
		};
		std::vector<TreeNodeState> tree_stack;

	public:
		ShardParser(DocumentEntry* e, std::shared_ptr<CollectionSchema> s)
			: entry(e), schema(s) {}

		// 基本接口
		bool getNextDocMsg() { return entry != nullptr; }
		doc_id_t getNowDocId() { return entry ? entry->doc_id : 0; }

		// 树结构接口
		void getNextDocTreeStructure() {
			tree_index = 0;
			tree_stack.clear();
		}

		// 获取当前节点的子节点数量
		size_t getCurrentChildCount() const {
			if (tree_index >= entry->json_tree.size()) return 0;
			return entry->json_tree[tree_index].size();
		}

		// 获取当前节点的field_id
		field_type_t getCurrentFieldId() const {
			if (tree_index >= entry->json_field_pool.size()) return 0;
			return entry->json_field_pool[tree_index].field_type_index;
		}

		// 移动树索引
		void incrementTreeIndex() { tree_index++; }
		size_t getTreeIndex() const { return tree_index; }
		void setTreeIndex(size_t idx) { tree_index = idx; }

		// 判断字段是否为null
		bool getNextValueIsNull(field_type_t field_id) {
			if (!entry || tree_index >= entry->json_field_pool.size()) return true;
			auto& point = entry->json_field_pool[tree_index];
			return point.begin == point.end;
		}

		// 获取字段值（返回字符串形式）
		template<typename T>
		std::pair<bool, std::string> getNextFieldValue(field_type_t field_id, time_t time) {
			if (!entry || tree_index >= entry->json_field_pool.size()) {
				return std::make_pair(false, std::string());
			}

			auto& point = entry->json_field_pool[tree_index];
			std::string value = entry->content.substr(point.begin, point.end - point.begin);

			// 检查删除标记
			bool not_deleted = (entry->timestamp <= time);
			return std::make_pair(not_deleted, value);
		}

		// 公共成员（与DocumentSSTableParser兼容）
		std::vector<tree_structure_t> now_doc_tree_structure;  // 适配后的树结构
		std::vector<std::pair<field_type_t, field_value_pos_in_columnar_data_t>> now_doc_metadata;
		size_t now_doc_tree_structure_index = 0;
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
		static std::string FileManager::serializeFieldValue(const FieldValue& val) {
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

		size_t sstable_size; // 用来记录当前的sstable的大小(粗略估计，只计算树结构和field value的值的大小，不加掩码大小)
		std::vector<std::pair<size_t, FieldValue>> field_value_list; 
		std::vector<std::vector<uint8_t>> columnar_data_correspond_parser_id_list; 
		std::vector<std::vector<bool>> columnar_data_is_deleted; 
		std::vector<field_value_pos_in_columnar_data_t> columnar_data_counts;  
		std::vector<tree_structure_t> new_sstable_doc_tree_structure;
		std::vector<std::pair<field_type_t, field_value_pos_in_columnar_data_t>> new_sstable_doc_metadata;
		std::vector<uint16_t> fa_point_list;
		std::vector<uint16_t> prev_same_field_type_pos_in_json_pool;
		std::unordered_map<uint32_t, uint8_t> dp;
		std::vector<std::vector<uint8_t>> lca_list; 
		std::shared_ptr<CollectionSchema> collection_schema;

		friend class DB;
	};
}