#pragma once

#include <memory>
#include <string>
#include <vector>
#include <utility>
#include "BACH/file/FileReader.h"
#include "BACH/utils/Options.h"
#include "BACH/utils/types.h"
#include "BACH/memory/DocumentCollectionManager.h"

namespace BACH
{
	/**
	 * 文档SSTable解析器
	 * 负责解析SSTable文件中的文档数据
	 */
	class DocumentSSTableParser
	{
	public:
		DocumentSSTableParser(std::shared_ptr<FileReader> fileReader, std::shared_ptr<Options> options, std::shared_ptr<CollectionSchema> schema);
		~DocumentSSTableParser() = default;

		/**
		 * 获取下一个文档消息
		 * @return 是否成功获取
		 */
		bool getNextDocMsg();

		/**
		 * 获取当前文档的树结构（CSR数据）
		 * @return 是否成功获取
		 */
		bool getNowDocTreeStructure();

		/**
		 * 获取当前文档的元数据
		 * @return 是否成功获取
		 */
		bool getNowDocMetaData();

		/**
		 * 获取当前文档指定字段的值
		 * @param field_idx 字段索引
		 * @return 字段值
		 */
		template<typename T>
		T getNowFieldValue(size_t field_idx);

		/**
		 * 获取当前文档的ID
		 * @return 当前文档ID
		 */
		doc_id_t getNowDocId() const { return doc_id_now; }

		/**
		 * 获取文档数量
		 * @return 文档数量
		 */
		size_t getDocCount() const { return doc_count; }

		/**
		 * 获取文档消息列表偏移量
		 * @return 文档消息列表偏移量
		 */
		uint64_t getDocMsgListOffset() const { return doc_msg_list_offset; }

		/**
		 * 获取树结构偏移量
		 * @return 树结构偏移量
		 */
		uint64_t getTreeStructureOffset() const { return tree_structure_offset; }

		/**
		 * 获取元数据偏移量
		 * @return 元数据偏移量
		 */
		uint64_t getMetadataOffset() const { return metadata_offset; }

		/**
		 * 获取列存数据偏移量
		 * @return 列存数据偏移量
		 */
		uint64_t getColumnarDataOffset() const { return columnar_data_offset; }

		/**
		 * 获取掩码偏移量
		 * @return 掩码偏移量
		 */
		uint64_t getMaskOffset() const { return mask_offset; }

		/**
		 * 获取特征偏移量
		 * @return 特征偏移量
		 */
		uint64_t getFeatureOffset() const { return feature_offset; }

	private:
		// 缓冲读取函数
		void ReadDocMsgListBuffer();
		void ReadCSRBuffer();
		void ReadMetadataBuffer();
		void ReadFixedLengthFieldDataBuffer(size_t field_idx);
		void ReadVariableLengthFieldDataBuffer(size_t field_idx);
		void ReadFieldOffsetBuffer(size_t field_idx);

		// 字段值获取辅助函数
		std::string getNowVariableLengthFieldValue(size_t field_idx);
		template<typename T>
		T getFixedLengthFieldValue(size_t field_idx);

	private:
		std::shared_ptr<FileReader> reader;
		std::shared_ptr<Options> options;
		std::shared_ptr<CollectionSchema> schema;

		// 文件结构信息
		doc_id_t doc_id_begin;
		doc_id_t doc_id_end;
		size_t doc_count;

		// 文件中各行的偏移量
		uint64_t doc_msg_list_offset;
		uint64_t tree_structure_offset;
		uint64_t metadata_offset;
		uint64_t columnar_data_offset;
		uint64_t mask_offset;
		uint64_t feature_offset;

		// 文档信息列表缓冲区
		std::string doc_msg_list_read_buffer;
		size_t doc_msg_list_buffer_pos;
		size_t doc_msg_list_buffer_len;
		size_t doc_cnt_now;
		doc_id_t doc_id_now;
		uint16_t doc_offset_now;
		uint16_t doc_offset_last;
		

		// CSR数据缓冲区
		std::string tree_structure_read_buffer;
		size_t tree_structure_buffer_pos;
		size_t tree_structure_buffer_len;
		size_t tree_structure_now_pos;
		std::vector<uint16_t> now_doc_tree_structure;
		size_t now_doc_tree_structure_index; // 用来指示当前now_doc_tree_structure遍历到了哪里，每次获取now_doc_tree_structure都会将这个赋值为0

		// 元数据缓冲区
		std::string metadata_read_buffer;
		size_t metadata_buffer_pos;
		size_t metadata_buffer_len;
		size_t metadata_now_pos;
		std::vector<std::pair<uint16_t, uint16_t>> now_doc_metadata;

		// 字段数据缓冲区（每个字段一个）
		std::vector<std::string> field_data_read_buffers;
		std::vector<size_t> field_data_buffer_pos;
		std::vector<size_t> field_data_buffer_len;
		std::vector<size_t> field_data_now_pos;

		// 变长字段的offset表缓冲区（每个字段一个）
		std::vector<std::string> field_offset_read_buffers;
		std::vector<size_t> field_offset_buffer_pos;
		std::vector<size_t> field_offset_buffer_len;
		std::vector<size_t> field_offset_now_pos;
		std::vector<size_t> field_offset_last_value; // 每个字段的上一个offset的值，用于和当前的获得的offset组合得到不定长数据的存放范围

		// 字段类型偏移量列表
		std::vector<uint64_t> field_type_offset_list; // 每个字段类型的偏移量
		std::vector<uint16_t> field_type_count; // 每个字段类型的计数
	};
}