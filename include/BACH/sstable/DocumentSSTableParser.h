#pragma once

#include <memory>
#include <string>
#include <vector>
#include <utility>
#include "BACH/file/FileReader.h"
#include "BACH/utils/Options.h"
#include "BACH/utils/types.h"
#include "BACH/memory/DocumentCollectionManager.h"
#include "BACH/memory/DocumentEntry.h"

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
		 * 获取当前文档指定字段的值
		 * @param field_id 字段索引
		 * @return 字段值
		 */
		template<typename T>
		std::pair<bool, T> getNowFieldValue(field_type_t field_id, time_t time);

		/**
		 * 获取下一个文档指定字段的掩码,在列存遍历字段的时候使用
		 * @param field_id 字段索引
		 * @return 字段掩码
		 */
		bool getNextMask(size_t field_id);

		/**
		 * 获取下一个文档指定字段的值,在列存遍历字段的时候使用
		 * @param field_id 字段索引
		 * @return 字段值
		 */
		template<typename T>
		std::pair<bool, T> getNextFieldValue(field_type_t field_id, time_t time);	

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
		 * 获取列存数据偏移量
		 * @return 列存数据偏移量
		 */
		uint64_t getColumnarDataOffset() const { return columnar_data_offset; }

		/**
		 * 获取列存数据offset列表偏移量
		 * @return 列存数据offset列表偏移量
		 */
		uint64_t getColumnarDataOffsetListOffset() const { return columnar_data_offset_list_offset; }

		/**
		 * 获取指定文档ID的文档条目
		 * @param doc_id 文档ID
		 * @return 文档条目指针
		 */
		std::shared_ptr<DocumentEntry> getDocumentEntry(doc_id_t doc_id);

		/**
		 * 获取指定文档ID的偏移量
		 * @param doc_id 文档ID
		 * @return 文档偏移量
		 */
		std::pair<doc_offset_t, doc_offset_t> getDocOffset(doc_id_t doc_id);


		void getNextNullMask(field_type_t field_id);

		/**
		 * 获取下一个指定字段的值是否为null
		 * @param field_id 字段索引
		 * @return 是否为null
		 */
		bool getNextValueIsNull(field_type_t field_id);

	private:
		// 缓冲读取函数
		void ReadDocMsgListBuffer();
		void ReadCSRBuffer();
		void ReadMetadataBuffer();
		void ReadFixedLengthFieldDataBuffer(size_t field_id);
		void ReadVariableLengthFieldDataBuffer(size_t field_id);
		void ReadFieldOffsetBuffer(size_t field_id);
		void ReadFieldNullMaskBuffer(size_t field_id);

		// 字段值获取辅助函数
		std::string getNowVariableLengthFieldValue(size_t field_id, time_t time);
		template<typename T>
		T getFixedLengthFieldValue(size_t field_id, time_t time);

	private:
		std::shared_ptr<FileReader> reader;
		std::shared_ptr<Options> options;
		std::shared_ptr<CollectionSchema> schema;

		// 文件结构信息
		doc_id_t doc_id_begin;
		doc_id_t doc_id_end;
		size_t doc_count;

		// 文件中各行的偏移量
		sstable_offset_t columnar_data_offset;
		sstable_offset_t columnar_data_offset_list_offset;
		sstable_offset_t doc_msg_list_offset;

		// 文档信息列表缓冲区
		std::string doc_msg_list_read_buffer;
		size_t doc_msg_list_buffer_pos;
		size_t doc_msg_list_buffer_len;
		size_t doc_cnt_now;
		doc_id_t doc_id_now;
		doc_offset_t doc_offset_now;
		doc_offset_t doc_offset_last;
		

		// 树结构数据缓冲区
		std::string tree_structure_read_buffer;
		size_t tree_structure_buffer_pos;
		size_t tree_structure_buffer_len;
		size_t tree_structure_now_pos;
		std::vector<tree_structure_t> now_doc_tree_structure;
		size_t now_doc_tree_structure_index; // 用来指示当前now_doc_tree_structure遍历到了哪里，每次获取now_doc_tree_structure都会将这个赋值为0
		std::vector<std::pair<field_type_t, field_value_pos_in_columnar_data_t>> now_doc_metadata;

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

		// 列存字段的掩码缓冲区（每个字段一个）
		std::vector<std::string> field_mask_read_buffers;
		std::vector<size_t> field_mask_buffer_pos;
		std::vector<size_t> field_mask_buffer_len;
		std::vector<size_t> field_mask_now_pos;
		std::vector<uint8_t> field_mask_now_value; // 记录每个字段的当前读出的掩码

		// 字段类型偏移量列表
		std::vector<sstable_offset_t> field_type_offset_list; // 每个字段类型的偏移量
		std::vector<uint64_t> field_data_len; // 每个字段类型的字段数据部分的长度，主要是为变长数据存的，定长数据就是sizeof(type)*field_type_count[i]，而变长数据就是变长数据的数据部分长度(不包括offset)
		std::vector<uint16_t> field_type_count; // 每个字段类型的计数
		std::vector<uint16_t> field_type_include_null_count; // 文档字段类型的字段数据包含null的计数

		// null掩码部分
		std::vector<std::string> field_null_mask_read_buffers;
		std::vector<size_t> field_null_mask_buffer_pos;
		std::vector<size_t> field_null_mask_buffer_len;
		std::vector<size_t> field_null_mask_now_pos;
		std::vector<uint8_t> field_null_mask_now_value;
		std::vector<uint8_t> field_null_mask_cnt; // 为field_null_mask_now_value计数，因为field_null_mask_now_value是uint8_t类型的，一个uint8_t实际上是8个null掩码，所以需要计数，范围是0～7
	};
}