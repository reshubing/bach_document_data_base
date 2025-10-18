#include "BACH/sstable/DocumentSSTableParser.h"
#include "BACH/utils/utils.h"
#include <iostream>

namespace BACH
{
	DocumentSSTableParser::DocumentSSTableParser(std::shared_ptr<FileReader> _fileReader, std::shared_ptr<Options> _options, std::shared_ptr<CollectionSchema> schema, doc_id_t doc_id_begin, doc_id_t doc_id_end, size_t doc_count) :
		reader_(_fileReader),
		options_(_options),
		schema_(schema),
		doc_id_begin_(doc_id_begin),
		doc_id_end_(doc_id_end),
		doc_count_(doc_count),
		doc_msg_list_offset_(0),
		tree_structure_offset_(0),
		metadata_offset_(0),
		columnar_data_offset_(0),
		mask_offset_(0),
		feature_offset_(0),
		doc_msg_list_buffer_pos_(0),
		doc_msg_list_buffer_len_(0),
		doc_cnt_now_(0),
		csr_buffer_pos_(0),
		csr_buffer_len_(0),
		csr_now_pos_(0),
		metadata_buffer_pos_(0),
		metadata_buffer_len_(0),
		metadata_now_pos_(0),
		doc_offset_last_(0)
	{
		// 读取文件末尾的偏移量信息
		// DocumentSSTableBuilder 在文件末尾写入各行的偏移量以及
		size_t field_num_in_doc_schema = schema_->fields.size();
		
		// 初始化字段缓冲区
		field_data_read_buffers_.resize(field_num_in_doc_schema);
		field_data_buffer_pos_.resize(field_num_in_doc_schema, 0);
		field_data_buffer_len_.resize(field_num_in_doc_schema, 0);
		field_data_now_pos_.resize(field_num_in_doc_schema, 0);
		field_offset_read_buffers_.resize(field_num_in_doc_schema);
		field_offset_buffer_pos_.resize(field_num_in_doc_schema, 0);
		field_offset_buffer_len_.resize(field_num_in_doc_schema, 0);
		field_offset_now_pos_.resize(field_num_in_doc_schema, 0);
		field_offset_last_value_.resize(field_num_in_doc_schema, 0);
		
		size_t offset_info_size = (5 + field_num_in_doc_schema) * sizeof(uint64_t) + field_num_in_doc_schema * sizeof(uint16_t); // 5个偏移量（不包括doc_id_list_offset_，它总是0）+ field_num_in_doc_schema个字段的数据个数+ field_num_in_doc_schema个字段的offset
		size_t offset_pos = reader_->file_size() - offset_info_size;



		std::string offset_buffer;
		offset_buffer.resize(offset_info_size);
		if (!reader_->fread(offset_buffer.data(), offset_info_size, offset_pos))
		{
			std::cout << "read fail offsets" << std::endl;
			exit(-1);
		}

		size_t offset = 0;
		doc_msg_list_offset_ = 0; // doc_msg_list总是从文件开始
		tree_structure_offset_ = util::GetDecodeFixed<uint64_t>(offset_buffer.data() + offset);
		offset += sizeof(uint64_t);
		metadata_offset_ = util::GetDecodeFixed<uint64_t>(offset_buffer.data() + offset);
		offset += sizeof(uint64_t);
		columnar_data_offset_ = util::GetDecodeFixed<uint64_t>(offset_buffer.data() + offset);
		offset += sizeof(uint64_t);
		mask_offset_ = util::GetDecodeFixed<uint64_t>(offset_buffer.data() + offset);
		offset += sizeof(uint64_t);
		feature_offset_ = util::GetDecodeFixed<uint64_t>(offset_buffer.data() + offset);

		for (size_t i = 0; i < field_num_in_doc_schema; ++i) {
			field_type_count_.push_back(util::GetDecodeFixed<uint16_t>(offset_buffer.data() + offset));
			offset += sizeof(uint16_t);
		}

		for (size_t i = 0; i < field_num_in_doc_schema; ++i) {
			field_type_offset_list_.push_back(util::GetDecodeFixed<uint64_t>(offset_buffer.data() + offset));
			offset += sizeof(uint64_t);
		}
		// // 读取文档范围信息（存储在doc_id_list行的开始）
		// size_t range_info_size = 2 * sizeof(doc_id_t);
		// std::string range_buffer;
		// range_buffer.resize(range_info_size);
		// if (!reader_->fread(range_buffer.data(), range_info_size, doc_id_list_offset_))
		// {
		// 	std::cout << "read fail doc range" << std::endl;
		// 	exit(-1);
		// }

		// doc_id_begin_ = util::GetDecodeFixed<doc_id_t>(range_buffer.data());
		// doc_id_end_ = util::GetDecodeFixed<doc_id_t>(range_buffer.data() + sizeof(doc_id_t));
		// doc_count_ = doc_id_end_ - doc_id_begin_ + 1;

		// // 初始化字段数据缓冲区
		// field_data_buffer_pos_.resize(doc_count_, 0);
		// field_data_buffer_len_.resize(doc_count_, 0);
		// field_data_now_pos_.resize(doc_count_, 0);
		// field_data_read_buffers_.resize(doc_count_);
	}

	bool DocumentSSTableParser::getNextDocMsg()
	{	
		if (doc_cnt_now_ >= doc_count_) {
			return false;
		}

		if (doc_msg_list_buffer_pos_ >= doc_msg_list_buffer_len_) {
			ReadDocMsgListBuffer();
		}
		
		doc_offset_last_ = doc_offset_now_;

		doc_id_now_ = util::GetDecodeFixed<doc_id_t>(doc_msg_list_read_buffer_.data() + doc_msg_list_buffer_pos_);
		doc_msg_list_buffer_pos_ += sizeof(doc_id_t);
		doc_offset_now_ = util::GetDecodeFixed<uint16_t>(doc_msg_list_read_buffer_.data() + doc_msg_list_buffer_pos_);
		doc_msg_list_buffer_pos_ += sizeof(uint16_t);

		doc_cnt_now_++;

		return true;
	}

	bool DocumentSSTableParser::getNowDocTreeStructure()
	{
		if (doc_cnt_now_ >= doc_count_)
		{
			return false;
		}

		csr_now_pos_ = 0;

		for (size_t i = doc_offset_last_; i < doc_offset_now_; ++i)
		{
			if (csr_buffer_pos_ >= csr_buffer_len_)
			{
				ReadCSRBuffer();
			}
			now_doc_csr_.push_back(util::GetDecodeFixed<uint16_t>(csr_read_buffer_.data() + csr_buffer_pos_));
			csr_buffer_pos_ += sizeof(uint16_t);

			csr_now_pos_++;
		}

		return true;
	}

	bool DocumentSSTableParser::getNowDocMetaData()
	{
		if (doc_cnt_now_ >= doc_count_)
		{
			return false;
		}

		metadata_now_pos_ = 0;

		for (size_t i = doc_offset_last_; i < doc_offset_now_; ++i)
		{
			if (metadata_buffer_pos_ >= metadata_buffer_len_)
			{
				ReadMetadataBuffer();
			}
			uint16_t field_type = util::GetDecodeFixed<uint16_t>(metadata_read_buffer_.data() + metadata_buffer_pos_);
			metadata_buffer_pos_ += sizeof(uint16_t);
			uint16_t field_pos = util::GetDecodeFixed<uint16_t>(metadata_read_buffer_.data() + metadata_buffer_pos_);
			metadata_buffer_pos_ += sizeof(uint16_t);
			now_doc_metadata_.emplace_back(field_type, field_pos);

			metadata_now_pos_++;
		}

		return true;
	}

	std::string DocumentSSTableParser::getNowFieldValue(size_t field_idx)
	{
		// 检查字段索引是否有效
		if (field_idx >= schema_->fields.size()) {
			return "";
		}

		FieldType field_type = schema_->fields[field_idx].type;

		// 检查当前字段遍历的位置是否超过字段数据个数
		if (field_offset_now_pos_[field_idx] >= field_type_count_[field_idx]) {
			return "";
		}

		// 根据字段类型解析数据
		switch (field_type) {
			case FieldType::STRING:
			case FieldType::ARRAY:
			case FieldType::BINARY: {
				// 变长数据：需要读取offset表和实际数据
				return getVariableLengthFieldValue(field_idx);
			}
			case FieldType::INT64: {
				return getFixedLengthFieldValue<int64_t>(field_idx);
			}
			case FieldType::INT32: {
				return getFixedLengthFieldValue<int32_t>(field_idx);
			}
			case FieldType::DOUBLE: {
				return getFixedLengthFieldValue<double>(field_idx);
			}
			case FieldType::BOOL: {
				return getFixedLengthFieldValue<bool>(field_idx);
			}
			case FieldType::TIMESTAMP: {
				return getFixedLengthFieldValue<int64_t>(field_idx);
			}
			default:
				return "";
		}
	}

	// 获取变长字段的值
	std::string DocumentSSTableParser::getNowVariableLengthFieldValue(size_t field_idx)
	{
		// 计算字段数据在文件中的起始位置
		uint64_t field_start_offset = columnar_data_offset_;
		if (field_idx > 0) {
			field_start_offset += field_type_offset_list_[field_idx - 1];
		}

		// 计算offset表的大小
		size_t offset_table_size = field_type_count_[field_idx] * sizeof(uint32_t);

		// 读取offset表
		if (field_offset_buffer_pos_[field_idx] >= field_offset_buffer_len_[field_idx]) {
			ReadFieldOffsetBuffer(field_idx);
		}

		// 从offset表中获取当前和下一个offset
		uint32_t current_offset = util::GetDecodeFixed<uint32_t>(
			field_offset_read_buffers_[field_idx].data() + field_offset_now_pos_[field_idx] * sizeof(uint32_t));
		
		field_offset_now_pos_[field_idx] ++;

		// 计算数据在文件中的位置
		uint64_t data_start_offset = field_start_offset + offset_table_size + field_offset_last_value_[field_idx];
		size_t data_size = current_offset - field_offset_last_value_[field_idx];


		std::string data_result;
		// 读取实际数据
		while (field_offset_buffer_pos_[field_idx] + data_size >=  field_offset_buffer_len_[field_idx]) {
			data_result += field_data_read_buffers_[field_idx].substr(field_data_buffer_pos_[field_idx], field_data_buffer_len_[field_idx] - field_data_buffer_pos_[field_idx]);
			field_data_now_pos_[field_idx] += field_data_buffer_len_[field_idx] - field_data_buffer_pos_[field_idx];
			field_data_buffer_pos_[field_idx] = 0;
			ReadVariableLengthFieldDataBuffer(field_idx);
		}

		data_result += field_data_read_buffers_[field_idx].substr(field_data_buffer_pos_[field_idx], data_size);
		field_data_now_pos_[field_idx] += data_size;
		field_data_buffer_pos_[field_idx] += data_size;

		field_offset_last_value_[field_idx] = current_offset;

		return data_result;
	}

	// 获取定长字段的值
	template<typename T>
	std::string DocumentSSTableParser::getFixedLengthFieldValue(size_t field_idx)
	{
		// 计算字段数据在文件中的起始位置
		uint64_t field_start_offset = columnar_data_offset_;
		if (field_idx > 0) {
			field_start_offset += field_type_offset_list_[field_idx - 1];
		}

		// 计算数据在文件中的位置
		uint64_t data_offset = field_start_offset + offset * sizeof(T);

		// 读取数据
		T value;
		if (!reader_->fread((char*)&value, sizeof(T), data_offset)) {
			return "";
		}

		// 转换为字符串
		if constexpr (std::is_same_v<T, bool>) {
			return value ? "true" : "false";
		} else {
			return std::to_string(value);
		}
	}

	// 读doc_id_list和doc_offset_list，在文件中是(doc_id_list[i],doc_offset_list[i])成对依次存放的
	void DocumentSSTableParser::ReadDocMsgListBuffer()
	{
		size_t singel_data_size = sizeof(doc_id_t) + sizeof(uint16_t); 
		doc_msg_list_buffer_pos_ = 0;
		doc_msg_list_buffer_len_ = std::min(options_->READ_DOCLIST_BUFFER_SIZE / singel_data_size,
			doc_count_ - doc_cnt_now_) * singel_data_size;
		doc_msg_list_read_buffer_.clear();
		doc_msg_list_read_buffer_.resize(doc_msg_list_buffer_len_);

		size_t read_pos = doc_msg_list_offset_ + doc_cnt_now_ * singel_data_size; 
		if (!reader_->fread(doc_msg_list_read_buffer_.data(), doc_msg_list_buffer_len_, read_pos))
		{
			std::cout << "read fail doc msg list buffer" << std::endl;
			exit(-1);
		}
	}

	void DocumentSSTableParser::ReadCSRBuffer()
	{
		size_t read_pos = tree_structure_offset_ + doc_offset_last_ * sizeof(uint16_t) + csr_now_pos_ * sizeof(uint16_t);

		csr_buffer_pos_ = 0;
		csr_buffer_len_ = (std::min(options_->READ_CSR_BUFFER_SIZE , metadata_offset_ - read_pos)) / sizeof(uint16_t) * sizeof(uint16_t);
		csr_read_buffer_.clear();
		csr_read_buffer_.resize(csr_buffer_len_);

		if (!reader_->fread(csr_read_buffer_.data(), csr_buffer_len_, read_pos))
		{
			std::cout << "read fail csr buffer" << std::endl;
			exit(-1);
		}
	}

	void DocumentSSTableParser::ReadMetadataBuffer()
	{
		size_t singel_data_size = sizeof(uint16_t) + sizeof(uint16_t); 
		size_t read_pos = metadata_offset_ + doc_offset_last_ * singel_data_size + metadata_now_pos_ * singel_data_size;

		metadata_buffer_pos_ = 0;
		metadata_buffer_len_ = std::min(options_->READ_METADATA_BUFFER_SIZE , columnar_data_offset_ - read_pos) / singel_data_size * singel_data_size;
		metadata_read_buffer_.clear();
		metadata_read_buffer_.resize(metadata_buffer_len_);

		if (!reader_->fread(metadata_read_buffer_.data(), metadata_buffer_len_, read_pos))
		{
			std::cout << "read fail metadata buffer" << std::endl;
			exit(-1);
		}
	}

	void DocumentSSTableParser::ReadVariableLengthFieldDataBuffer(size_t field_idx)
	{

		size_t read_size = std::min(options_->READ_VARIABLE_LENGTH_FIELD_DATA_BUFFER_SIZE, field_type_offset_list_[field_idx] - field_type_count_[field_idx] * sizeof(uint32_t) - field_data_now_pos_[field_idx]);

		field_data_buffer_pos_[field_idx] = 0;
		field_data_buffer_len_[field_idx] = read_size;
		field_data_read_buffers_[field_idx].clear();
		field_data_read_buffers_[field_idx].resize(read_size);

		// 计算读取位置
		size_t read_pos = columnar_data_offset_ + field_type_count_[field_idx] * sizeof(uint32_t) + field_data_now_pos_[field_idx];
		if (!reader_->fread(field_data_read_buffers_[field_idx].data(), read_size, read_pos))
		{
			std::cout << "read fail field data buffer" << std::endl;
			exit(-1);
		}
	}

	void DocumentSSTableParser::ReadFieldOffsetBuffer(size_t field_idx)
	{
		// 计算字段数据在文件中的起始位置
		uint64_t field_start_offset = columnar_data_offset_;
		if (field_idx > 0) {
			field_start_offset += field_type_offset_list_[field_idx - 1];
		}

		// 计算offset表的大小
		size_t offset_table_size = field_type_count_[field_idx] * sizeof(uint32_t);

		// 计算需要读取的offset大小
		size_t remaining_offset = offset_table_size - field_offset_now_pos_[field_idx];
		size_t read_size = std::min(options_->READ_FIELD_DATA_BUFFER_SIZE, remaining_offset);

		field_offset_buffer_pos_[field_idx] = 0;
		field_offset_buffer_len_[field_idx] = read_size;
		field_offset_read_buffers_[field_idx].clear();
		field_offset_read_buffers_[field_idx].resize(read_size);

		// 计算读取位置
		size_t read_pos = field_start_offset + field_offset_now_pos_[field_idx];
		if (!reader_->fread(field_offset_read_buffers_[field_idx].data(), read_size, read_pos))
		{
			std::cout << "read fail field offset buffer" << std::endl;
			exit(-1);
		}

		field_offset_now_pos_[field_idx] += read_size;
	}
}
