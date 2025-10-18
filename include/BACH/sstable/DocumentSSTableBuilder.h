#pragma once

#include <memory>
#include <string>
#include <vector>
#include <utility>
#include <sul/dynamic_bitset.hpp>
#include "BACH/file/FileWriter.h"
#include "BACH/memory/DocumentCollectionManager.h"
#include "BACH/memory/DocumentEntry.h"
#include "BACH/utils/types.h"
#include "BACH/utils/Options.h"

namespace BACH
{
	/**
	 * 文档SSTable构建器
	 * 负责将内存中的文档数据构建为SSTable文件
	 * 参考SSTableBuilder的设计模式，采用增量构建方式
	 */
	class DocumentSSTableBuilder
	{
	public:
		explicit DocumentSSTableBuilder(std::shared_ptr<FileWriter> _fileWriter, std::shared_ptr<Options> _options);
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
		uint16_t storeVariableLengthData(const std::string& value, std::pair<std::string, std::string>& field_pair);
		uint16_t storeFixedLengthData(const std::string& value, FieldType type, std::string& data_buffer);

		// 行构建和写入
		void buildAndWriteRows();
		uint64_t getCurrentFileOffset();
		void writeDocIdLists();
		std::string buildTreeStructureRow();
		std::string buildMetadataRow();
		std::string buildColumnarDataRow();
		std::string buildMaskRow();
		std::string buildFeatureRow();
		void writeRow(const std::string& row_data);
		void writeOffsetsAtEnd();

		// CSR数据管理
		void serializeCurrentCSRData();

		// 文件路径生成
		static std::string GenerateSSTableFilePath(
			std::shared_ptr<DocumentShard> shard,
			const DocumentCollectionManager& collection_manager,
			std::shared_ptr<Options> options);

	private:
		std::shared_ptr<FileWriter> writer;
		std::shared_ptr<Options> options;
		std::shared_ptr<CollectionSchema> document_schema_;

		// 文档范围
		doc_id_t doc_id_begin_;
		doc_id_t doc_id_end_;

		// 各行在文件中的offset
		// uint64_t doc_id_list_offset_; // doc_id_list的索引,永远是0
		uint64_t tree_structure_offset_; // csr行的索引
		uint64_t metadata_offset_; // csr行对应的data存放行的索引
		uint64_t columnar_data_offset_; // 列式数据行的索引
		uint64_t mask_offset_; // mask行的索引
		uint64_t feature_offset_; // feature行的索引

		// 文档数据
		//singel_json_field_type_and_pos_in_columnar_data_与csr_list对齐 （行存）
		//mask_list与document_field_data_、document_field_type_count_对齐 （列存）
		//document_field_data_指示列存元素存放在singel_json_field_type_and_pos_in_columnar_data_中的位置
		//document_field_type_count_对document_field_data_进行计数，count指示对应字段的列存元素个数，这两个vector.size()为schema中的字段个数
		std::vector<uint16_t> document_field_type_count_; // 文档字段类型的字段数据计数
		std::vector<std::pair<std::string, std::string>> document_field_data_; // 文档的字段数据
		std::vector<std::pair<uint16_t, uint16_t>> singel_json_field_type_and_pos_in_columnar_data_; // first为字段类型,second为字段在列式数据中的位置,与memorymanager中的doc_pool对齐的

		// CSR数据
		std::vector<uint16_t> csr_list;

		// 用于生成mask掩码,mask_list[i][j]表示document_field_data_[i]中的第j个元素与第j-1个元素的LCA的深度,后续通过深度转为掩码,最后再通过掩码转为csr_list中的位置 
		std::vector<std::vector<uint8_t>> mask_list;


		// 用于找LCA
		std::vector<uint16_t> fa_point_list; //维护json_tree中每个节点的父节点
		std::vector<uint16_t> prev_same_field_type_pos_in_json_pool; //用于存上一个此字段类型在json_pool中的位置
		std::unordered_map<uint32_t, uint8_t> dp; // hashmap dp[i<<16+j] 为节点i和节点j的LCA的深度

		// 用于根据doc_id找相应的csr、mask、singel_json_field_type_and_pos_in_columnar_data_
		std::vector<doc_id_t> doc_id_list;
		std::vector<uint16_t> doc_offset_list; // 用于记录doc_id_list中每个doc_id在csr、singel_json_field_type_and_pos_in_columnar_data_（csr、singel_json_field_type_and_pos_in_columnar_data_是对齐的）中的位置，位置为[doc[i-1],doc[i])

		// 记录列存数据的每类字段的offset，第i个字段的区间为[field_type_offset_list[i-1],field_type_offset_list[i])
		std::vector<uint64_t> field_type_offset_list;
	};
}
