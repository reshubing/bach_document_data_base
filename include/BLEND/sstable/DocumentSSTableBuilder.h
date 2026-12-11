#pragma once

#include <memory>
#include <string>
#include <vector>
#include <utility>
#include <sul/dynamic_bitset.hpp>
#include "BLEND/file/FileWriter.h"
#include "BLEND/memory/DocumentCollectionManager.h"
#include "BLEND/memory/DocumentEntry.h"
#include "BLEND/utils/types.h"
#include "BLEND/utils/Options.h"

namespace BLEND
{
	/**
	 * 文档SSTable构建器
	 * 负责将内存中的文档数据构建为SSTable文件
	 * 参考SSTableBuilder的设计模式，采用增量构建方式
	 */
	class DocumentSSTableBuilder
	{
	public:
		explicit DocumentSSTableBuilder(std::shared_ptr<FileWriter> fileWriter, std::shared_ptr<Options> options);
		~DocumentSSTableBuilder() = default;

		/**
		 * 设置集合schema
		 * @param schema 集合schema
		 */
		void SetSchema(std::shared_ptr<CollectionSchema> schema);

		/**
		 * 设置文档ID范围
		 * @param doc_id_begin 起始文档ID
		 * @param doc_id_end 结束文档ID
		 */
		void SetDocIdRange(doc_id_t doc_id_begin, doc_id_t doc_id_end);

		/**
		 * 添加文档数据
		 * @param entry 文档条目（可修改，用于排序等操作）
		 */
		void AddDocument(DocumentEntry& entry);

		/**
		 * 整理SSTable信息并返回位图（预留接口）
		 */
		sul::dynamic_bitset<>* ArrangeSSTableInfo();

		/**
		 * 完成SSTable构建并刷新到磁盘
		 */
		void Finish();

	private:
		// 递归辅助函数
		void traverseNode(const DocumentEntry& entry, size_t node_idx, uint8_t high);

		// 数据存储
		uint16_t storeVariableLengthData(field_type_t field_id, const std::string& value, std::pair<std::string, std::string>& field_pair);
		uint16_t storeFixedLengthData(field_type_t field_id, const std::string& value, FieldType type, std::string& data_buffer);

		// 行构建和写入
		void buildAndWriteRows();
		uint64_t getCurrentFileOffset();
		std::string buildTreeStructureRow();
		std::string buildColumnarDataRow();
		std::string buildColumnarDataOffsetListRow();
		void writeDocIdLists();
		void writeRow(const std::string& row_data);
		void writeOffsetsAtEnd();

		// 落盘compaction后生成新的合并后sstable
		void writeSingelJsonTreeStructure(std::vector<tree_structure_t>& doc_tree_structure, std::vector<std::pair<field_type_t, field_value_pos_in_columnar_data_t>>& doc_metadata);
		void writeSingelFieldValue(field_type_t field_id, const std::string& value);
		void writeVariableLengthDataOffsetList(field_type_t field_id, const std::vector<sstable_offset_t>& offset_list);
		void writeNullMaskList(field_type_t field_id, const std::vector<bool>& null_mask);
		void writeMaskList(field_type_t field_id, std::vector<uint8_t>& mask_list);

		// DFS数据管理
		void serializeCurrentDFSData();

		// 获取doc_id的bitmap
		sul::dynamic_bitset<>* GetSSTableDocBitmap();

		// 用于FileManager访问的成员
		size_t doc_count;
		std::vector<doc_id_t> doc_id_list;
		std::vector<doc_offset_t> doc_offset_list;
		// doc 级删除标记（墓碑）时间戳，与 doc_id_list/doc_offset_list 一一对齐。
		// delete_ts == 0 表示存活文档；> 0 表示墓碑（删除时间戳），墓碑通常树为空。
		std::vector<time_t> doc_delete_ts_list;


	private:
		std::shared_ptr<FileWriter> writer;
		std::shared_ptr<Options> options;
		std::shared_ptr<CollectionSchema> document_schema;

		// 文档范围
		doc_id_t doc_id_begin;
		doc_id_t doc_id_end;

		// 各行在文件中的offset
		// uint64_t tree_structure_offset; // dfs行的索引,永远是0
		sstable_offset_t columnar_data_offset; // 列式数据行的索引
		sstable_offset_t columnar_data_offset_list_offset; // 列式数据行的索引列表的索引
		sstable_offset_t doc_msg_list_offset; // doc_id_list的索引

		// 文档数据
		std::vector<uint32_t> field_type_count; // 文档字段类型的字段数据计数
		std::vector<uint64_t> field_data_len; // 文档字段类型的字段数据长度，主要是为变长数据存的，定长数据就是sizeof(type)*field_type_count[i]，而变长数据就是变长数据的数据部分长度
		std::vector<uint32_t> field_type_include_null_count; // 文档字段类型的字段数据包含null的计数
		std::vector<std::vector<uint64_t>> field_type_include_null_bitmap; // field_id对应的null掩码的bitmap
		std::vector<std::pair<std::string, std::string>> document_field_data; // 文档的字段数据
		std::vector<std::pair<field_type_t, uint32_t>> singel_json_field_type_and_pos_in_columnar_data; // first为字段类型,second为字段在列式数据中的位置,与memorymanager中的doc_pool对齐的
		// singel_json_field_type_and_pos_in_columnar_data的first字段类型如果是非叶子节点的字段，那么seconde就是非叶子节点的值（group 的主键）

		// DFS数据
		std::vector<tree_structure_t> dfs_list;

		// 用于生成mask掩码,mask_list[i][j]表示document_field_data[i]中的第j个元素与第j-1个元素的LCA的深度,后续通过深度转为掩码
		std::vector<std::vector<uint8_t>> mask_list;


		// 用于找LCA
		std::vector<size_t> fa_point_list; //维护json_tree中每个节点的父节点
		std::vector<size_t> prev_same_field_type_pos_in_json_pool; //用于存上一个此字段类型在json_pool中的位置
		std::unordered_map<uint64_t, uint8_t> dp; // hashmap (i<<32)|j 为节点i和节点j的LCA的深度

		// 记录列存数据的每类字段的offset，第i个字段的区间为[field_type_offset_list[i-1],field_type_offset_list[i])
		std::vector<sstable_offset_t> field_type_offset_list;

		// FileManager需要访问这些私有成员
		friend class FileManager;
	};
}
