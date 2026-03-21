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
		DocumentSSTableParser(FileReader* fileReader, std::shared_ptr<Options> options, std::shared_ptr<CollectionSchema> document_schema);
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
		bool getNextDocTreeStructure();

		/**
		 * 获取当前文档指定字段的值,在列存遍历字段的时候使用,每次调用都会获取当前字段的值，当前字段的计数index会自动++
		 * getNowFieldValue会根据now_pos来得到当前遍历的值，并且会now_pos++，下一次调用getNowFieldValue就会得到下一个值 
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
		uint64_t getTreeStructureOffset() const { return 0; }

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


		bool getNextNullMask(field_type_t field_id);

		/**
		 * 获取下一个指定字段的值是否为null
		 * @param field_id 字段索引
		 * @return 是否为null
		 */
		bool getNextValueIsNull(field_type_t field_id);

		// 根据bitmap对bitmap中值为1的相应位对应的列存值进行过滤
		template<typename T>
		void filter_columnar_data_by_bitmap(field_type_t field_id, std::vector<uint64_t>& bitmap, const ValueFilter<T>& value_filter, time_t time);

		// 获得field_id属性的所有null掩码
		void get_all_null_mask_for_field_id(field_type_t field_id, std::vector<uint64_t>& bitmap);

		// 获得field_id属性的对第k层的mask掩码
		void get_kth_mask_for_field_id(field_type_t field_id, std::vector<uint64_t>& bitmap, size_t k);

		// x到lca的过滤
		template<typename T>
		std::vector<uint64_t> filter_columnar_data_by_bitmap_from_x_to_lca(field_type_t field_id_x, field_type_t field_id_lca, std::vector<uint64_t>& bitmap_x, const ValueFilter<T>& value_filter, time_t time);

		// lca到y的过滤
		std::vector<uint64_t> filter_columnar_data_by_bitmap_from_lca_to_y(field_type_t field_id_lca, field_type_t field_id_y, std::vector<uint64_t>& bitmap_lca);

		/**
		 * 获取当前文档元数据的引用（用于FileManager）
		 * @return 当前文档元数据
		 */
		const std::vector<std::pair<field_type_t, field_value_pos_in_columnar_data_t>>& getNowDocMetadata() const { return now_doc_metadata; }

		/**
		 * 获取当前树结构索引（用于FileManager）
		 * @return 当前树结构索引
		 */
		size_t getNowDocTreeStructureIndex() const { return now_doc_tree_structure_index; }

		/**
		 * 设置当前树结构索引（用于FileManager）
		 * @param index 新的索引值
		 */
		void setNowDocTreeStructureIndex(size_t index) { now_doc_tree_structure_index = index; }

		/**
		 * 获取当前树结构数据（用于FileManager）
		 * @return 当前树结构数据
		 */
		const std::vector<tree_structure_t>& getNowDocTreeStructure() const { return now_doc_tree_structure; }

		/**
		 * 增加当前树结构索引（用于FileManager）
		 * @return 增加前的索引值
		 */
		size_t incrementAndGetNowDocTreeStructureIndex() { return now_doc_tree_structure_index++; }

		/**
		 * 获取指定位置的固定长度字段值（用于Transaction）
		 * @param field_id 字段索引
		 * @param pos 列存数据位置
		 * @param time 时间戳
		 * @return 字段值
		 */
		template<typename T>
		std::pair<bool, T> getSpecialPositionFieldValue(field_type_t field_id, field_value_pos_in_columnar_data_t pos, time_t time);

	private:
		// 缓冲读取函数
		void ReadDocMsgListBuffer();
		void ReadCSRBuffer();
		void ReadTreeStructureBuffer();
		void ReadMetadataBuffer();
		void ReadFixedLengthFieldDataBuffer(field_type_t field_id);
		void ReadVariableLengthFieldDataBuffer(field_type_t field_id);
		void ReadFieldOffsetBuffer(field_type_t field_id);
		void ReadFieldNullMaskBuffer(field_type_t field_id);
		void ReadSpecialPositionFixedLengthFieldDataBuffer(field_type_t field_id, size_t read_begin_pos);
		void ReadSpecialPositionVariableLengthFieldDataBuffer(field_type_t field_id, size_t read_begin_pos);
		void ReadSpecialPositionFieldOffsetBuffer(field_type_t field_id, size_t read_begin_pos);
		void ReadFieldMaskBuffer(field_type_t field_id);
		size_t getFieldSectionSize(field_type_t field_id) const;
		size_t getVariableOffsetBytes(field_type_t field_id) const;
		size_t getNullMaskBytes(field_type_t field_id) const;
		size_t getStoredMaskBytes(field_type_t field_id) const;

		// 字段值获取辅助函数
		std::pair<bool, std::string> getNowVariableLengthFieldValue(field_type_t field_id, time_t time);
		std::pair<bool, std::string> getVariableLengthFieldValueByPosInColumnarData(field_type_t field_id, field_value_pos_in_columnar_data_t field_value_pos_in_columnar_data, time_t time);
		template<typename T>
		std::pair<bool, T> getFixedLengthFieldValue(field_type_t field_id, time_t time);
		template<typename T>
		std::pair<bool, T> getFixedLengthFieldValueByPosInColumnarData(field_type_t field_id, field_value_pos_in_columnar_data_t field_value_pos_in_columnar_data, time_t time);

	private:
		FileReader* reader;
		std::shared_ptr<Options> options;
		std::shared_ptr<CollectionSchema> document_schema;

		// 文件结构信息
		doc_id_t doc_id_begin;
		doc_id_t doc_id_end;
		size_t doc_count;

		// 文件中各行的偏移量
		sstable_offset_t tree_structure_offset;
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
		std::vector<uint64_t> field_mask_now_value; // 记录每个字段的当前读出的掩码

		// 字段类型偏移量列表
		std::vector<sstable_offset_t> field_type_offset_list; // 每个字段类型的偏移量
		std::vector<uint64_t> field_data_len; // 每个字段类型的字段数据部分的长度，主要是为变长数据存的，定长数据就是sizeof(type)*field_type_count[i]，而变长数据就是变长数据的数据部分长度(不包括offset)
		std::vector<uint32_t> field_type_count; // 每个字段类型的计数
		std::vector<uint32_t> field_type_include_null_count; // 文档字段类型的字段数据包含null的计数

		// null掩码部分
		std::vector<std::string> field_null_mask_read_buffers;
		std::vector<size_t> field_null_mask_buffer_pos;
		std::vector<size_t> field_null_mask_buffer_len;
		std::vector<size_t> field_null_mask_now_pos;
		std::vector<uint64_t> field_null_mask_now_value;
		std::vector<uint8_t> field_null_mask_cnt; // 为field_null_mask_now_value计数，每个 uint64_t 对应 64 个 null 掩码位

		friend class FileManager;
	};
}
