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
		DocumentSSTableParser(std::shared_ptr<FileReader> _fileReader, std::shared_ptr<Options> _options, std::shared_ptr<CollectionSchema> schema, doc_id_t doc_id_begin, doc_id_t doc_id_end, size_t doc_count);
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
		 * 获取指定字段的值
		 * @param field_idx 字段索引
		 * @param offset 偏移量
		 * @return 字段值
		 */
		std::string getFieldValue(size_t field_idx, size_t offset);

		/**
		 * 获取文档数量
		 * @return 文档数量
		 */
		size_t getDocCount() const { return doc_count_; }

	private:
		// 缓冲读取函数
		void ReadDocMsgListBuffer();
		void ReadCSRBuffer();
		void ReadMetadataBuffer();
		void ReadFieldDataBuffer(size_t field_idx);
		void ReadFieldOffsetBuffer(size_t field_idx);

		// 字段值获取辅助函数
		std::string getVariableLengthFieldValue(size_t field_idx, size_t offset);
		template<typename T>
		std::string getFixedLengthFieldValue(size_t field_idx, size_t offset);

	private:
		std::shared_ptr<FileReader> reader_;
		std::shared_ptr<Options> options_;
		std::shared_ptr<CollectionSchema> schema_;

		// 文件结构信息
		doc_id_t doc_id_begin_;
		doc_id_t doc_id_end_;
		size_t doc_count_;

		// 文件中各行的偏移量
		uint64_t doc_msg_list_offset_;
		uint64_t tree_structure_offset_;
		uint64_t metadata_offset_;
		uint64_t columnar_data_offset_;
		uint64_t mask_offset_;
		uint64_t feature_offset_;

		// 文档信息列表缓冲区
		std::string doc_msg_list_read_buffer_;
		size_t doc_msg_list_buffer_pos_;
		size_t doc_msg_list_buffer_len_;
		size_t doc_cnt_now_;
		doc_id_t doc_id_now_;
		uint16_t doc_offset_now_;
		uint16_t doc_offset_last_;
		

		// CSR数据缓冲区
		std::string csr_read_buffer_;
		size_t csr_buffer_pos_;
		size_t csr_buffer_len_;
		size_t csr_now_pos_;
		std::vector<uint16_t> now_doc_csr_;

		// 元数据缓冲区
		std::string metadata_read_buffer_;
		size_t metadata_buffer_pos_;
		size_t metadata_buffer_len_;
		size_t metadata_now_pos_;
		std::vector<std::pair<uint16_t, uint16_t>> now_doc_metadata_;

		// 字段数据缓冲区（每个字段一个）
		std::vector<std::string> field_data_read_buffers_;
		std::vector<size_t> field_data_buffer_pos_;
		std::vector<size_t> field_data_buffer_len_;
		std::vector<size_t> field_data_now_pos_;

		// 变长字段的offset表缓冲区（每个字段一个）
		std::vector<std::string> field_offset_read_buffers_;
		std::vector<size_t> field_offset_buffer_pos_;
		std::vector<size_t> field_offset_buffer_len_;
		std::vector<size_t> field_offset_now_pos_;
		std::vector<size_t> field_offset_last_value_; // 每个字段的上一个offset的值，用于和当前的获得的offset组合得到不定长数据的存放范围

		// 字段类型偏移量列表
		std::vector<uint64_t> field_type_offset_list_; // 每个字段类型的偏移量
		std::vector<uint16_t> field_type_count_; // 每个字段类型的计数
	};
}