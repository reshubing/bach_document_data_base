#include "BACH/sstable/DocumentSSTableParser.h"
#include "BACH/utils/utils.h"
#include <iostream>

namespace BACH
{
	DocumentSSTableParser::DocumentSSTableParser(std::shared_ptr<FileReader> fileReader, std::shared_ptr<Options> options, std::shared_ptr<CollectionSchema> schema) :
		reader(fileReader),
		options(options),
		schema(schema),
		doc_id_begin(0),
		doc_id_end(0),
		doc_count(0),
		doc_msg_list_offset(0),
		tree_structure_offset(0),
		metadata_offset(0),
		columnar_data_offset(0),
		mask_offset(0),
		feature_offset(0),
		doc_msg_list_buffer_pos(0),
		doc_msg_list_buffer_len(0),
		doc_cnt_now(0),
		tree_structure_buffer_pos(0),
		tree_structure_buffer_len(0),
		tree_structure_now_pos(0),
		metadata_buffer_pos(0),
		metadata_buffer_len(0),
		metadata_now_pos(0),
		doc_offset_last(0)
	{
		// 读取文件末尾的偏移量信息
		// DocumentSSTableBuilder 在文件末尾写入各行的偏移量以及
		size_t field_num_in_doc_schema = schema->fields.size();
		
		// 初始化字段缓冲区
		field_data_read_buffers.resize(field_num_in_doc_schema);
		field_data_buffer_pos.resize(field_num_in_doc_schema, 0);
		field_data_buffer_len.resize(field_num_in_doc_schema, 0);
		field_data_now_pos.resize(field_num_in_doc_schema, 0);
		field_offset_read_buffers.resize(field_num_in_doc_schema);
		field_offset_buffer_pos.resize(field_num_in_doc_schema, 0);
		field_offset_buffer_len.resize(field_num_in_doc_schema, 0);
		field_offset_now_pos.resize(field_num_in_doc_schema, 0);
		field_offset_last_value.resize(field_num_in_doc_schema, 0);
		
		size_t offset_info_size = (5 + field_num_in_doc_schema) * sizeof(uint64_t) + field_num_in_doc_schema * sizeof(uint16_t) + sizeof(uint32_t); // 5个偏移量（不包括doc_id_list_offset_，它总是0）+ field_num_in_doc_schema个字段的数据个数+ field_num_in_doc_schema个字段的offset + doc_count
		size_t offset_pos = reader->file_size() - offset_info_size;



		std::string offset_buffer;
		offset_buffer.resize(offset_info_size);
		if (!reader->fread(offset_buffer.data(), offset_info_size, offset_pos))
		{
			std::cout << "read fail offsets" << std::endl;
			exit(-1);
		}

		size_t offset = 0;
		doc_msg_list_offset = 0; // doc_msg_list总是从文件开始
		tree_structure_offset = util::GetDecodeFixed<uint64_t>(offset_buffer.data() + offset);
		offset += sizeof(uint64_t);
		metadata_offset = util::GetDecodeFixed<uint64_t>(offset_buffer.data() + offset);
		offset += sizeof(uint64_t);
		columnar_data_offset = util::GetDecodeFixed<uint64_t>(offset_buffer.data() + offset);
		offset += sizeof(uint64_t);
		mask_offset = util::GetDecodeFixed<uint64_t>(offset_buffer.data() + offset);
		offset += sizeof(uint64_t);
		feature_offset = util::GetDecodeFixed<uint64_t>(offset_buffer.data() + offset);

		for (size_t i = 0; i < field_num_in_doc_schema; ++i) {
			field_type_count.push_back(util::GetDecodeFixed<uint16_t>(offset_buffer.data() + offset));
			offset += sizeof(uint16_t);
		}

		for (size_t i = 0; i < field_num_in_doc_schema; ++i) {
			field_type_offset_list.push_back(util::GetDecodeFixed<uint64_t>(offset_buffer.data() + offset));
			offset += sizeof(uint64_t);
		}

		doc_count = util::GetDecodeFixed<uint32_t>(offset_buffer.data() + offset);
		offset += sizeof(uint32_t);
	}

	bool DocumentSSTableParser::getNextDocMsg()
	{
		if (doc_cnt_now >= doc_count) {
			return false;
		}

		if (doc_msg_list_buffer_pos >= doc_msg_list_buffer_len) {
			ReadDocMsgListBuffer();
		}

		doc_offset_last = doc_offset_now;

		doc_id_now = util::GetDecodeFixed<doc_id_t>(doc_msg_list_read_buffer.data() + doc_msg_list_buffer_pos);
		doc_msg_list_buffer_pos += sizeof(doc_id_t);
		doc_offset_now = util::GetDecodeFixed<uint16_t>(doc_msg_list_read_buffer.data() + doc_msg_list_buffer_pos);
		doc_msg_list_buffer_pos += sizeof(uint16_t);

		doc_cnt_now++;

		return true;
	}

	bool DocumentSSTableParser::getNowDocTreeStructure()
	{
		if (doc_cnt_now >= doc_count)
		{
			return false;
		}

		tree_structure_now_pos = 0;
		now_doc_tree_structure.clear();

		for (size_t i = doc_offset_last; i < doc_offset_now; ++i)
		{
			if (tree_structure_buffer_pos >= tree_structure_buffer_len)
			{
				ReadCSRBuffer();
			}
			now_doc_tree_structure.push_back(util::GetDecodeFixed<uint16_t>(tree_structure_read_buffer.data() + tree_structure_buffer_pos));
			tree_structure_buffer_pos += sizeof(uint16_t);

			tree_structure_now_pos++;
		}
		now_doc_tree_structure_index = 0;

		return true;
	}

	bool DocumentSSTableParser::getNowDocMetaData()
	{
		if (doc_cnt_now >= doc_count)
		{
			return false;
		}

		metadata_now_pos = 0;
		now_doc_metadata.clear();

		for (size_t i = doc_offset_last; i < doc_offset_now; ++i)
		{
			if (metadata_buffer_pos >= metadata_buffer_len)
			{
				ReadMetadataBuffer();
			}
			uint16_t field_type = util::GetDecodeFixed<uint16_t>(metadata_read_buffer.data() + metadata_buffer_pos);
			metadata_buffer_pos += sizeof(uint16_t);
			uint16_t field_pos = util::GetDecodeFixed<uint16_t>(metadata_read_buffer.data() + metadata_buffer_pos);
			metadata_buffer_pos += sizeof(uint16_t);
			now_doc_metadata.emplace_back(field_type, field_pos);

			metadata_now_pos++;
		}

		return true;
	}

	template<typename T>
	T DocumentSSTableParser::getNowFieldValue(size_t field_idx)
	{
		// 检查字段索引是否有效
		if (field_idx >= schema->fields.size()) {
			if constexpr (std::is_same_v<T, std::string>) {
				return "";
			} else {
				return T{};
			}
		}

		FieldType field_type = schema->fields[field_idx].type;

		// 检查当前字段遍历的位置是否超过字段数据个数
		if (field_offset_now_pos[field_idx] >= field_type_count[field_idx]) {
			if constexpr (std::is_same_v<T, std::string>) {
				return "";
			} else {
				return T{};
			}
		}

		// 根据字段类型解析数据
		switch (field_type) {
			case FieldType::STRING:
			case FieldType::ARRAY:
			case FieldType::BINARY: {
				// 变长数据：需要读取offset表和实际数据，返回std::string
				return getNowVariableLengthFieldValue(field_idx);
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
				if constexpr (std::is_same_v<T, std::string>) {
					return "";
				} else {
					return T{};
				}
		}
	}

	// 获取变长字段的值
	std::string DocumentSSTableParser::getNowVariableLengthFieldValue(size_t field_idx)
	{
		// 计算字段数据在文件中的起始位置
		uint64_t field_start_offset = columnar_data_offset;
		if (field_idx > 0) {
			field_start_offset += field_type_offset_list[field_idx - 1];
		}

		// 计算offset表的大小
		size_t offset_table_size = field_type_count[field_idx] * sizeof(uint32_t);

		// 读取offset表
		if (field_offset_buffer_pos[field_idx] >= field_offset_buffer_len[field_idx]) {
			ReadFieldOffsetBuffer(field_idx);
		}

		// 从offset表中获取当前和下一个offset,此时field_idx的列存数据范围为[field_offset_last_value[field_idx], current_offset)
		uint32_t current_offset = util::GetDecodeFixed<uint32_t>(
			field_offset_read_buffers[field_idx].data() + field_offset_now_pos[field_idx] * sizeof(uint32_t));

		field_offset_now_pos[field_idx] ++;

		// 计算数据在文件中的位置
		uint64_t data_start_offset = field_start_offset + offset_table_size + field_offset_last_value[field_idx];
		size_t data_size = current_offset - field_offset_last_value[field_idx];


		std::string data_result;
		// 读取实际数据
		while (field_data_buffer_pos[field_idx] + data_size >=  field_data_buffer_len[field_idx]) {
			data_result += field_data_read_buffers[field_idx].substr(field_data_buffer_pos[field_idx], field_data_buffer_len[field_idx] - field_data_buffer_pos[field_idx]);
			data_size -= field_data_buffer_len[field_idx] - field_data_buffer_pos[field_idx];
			field_data_now_pos[field_idx] += field_data_buffer_len[field_idx] - field_data_buffer_pos[field_idx];
			ReadVariableLengthFieldDataBuffer(field_idx);
		}

		data_result += field_data_read_buffers[field_idx].substr(field_data_buffer_pos[field_idx], data_size);
		field_data_now_pos[field_idx] += data_size;
		field_data_buffer_pos[field_idx] += data_size;

		field_offset_last_value[field_idx] = current_offset;

		return data_result;
	}

	// 获取定长字段的值
	template<typename T>
	T DocumentSSTableParser::getFixedLengthFieldValue(size_t field_idx)
	{
		// 计算字段数据在文件中的起始位置
		uint64_t field_start_offset = columnar_data_offset;
		if (field_idx > 0) {
			field_start_offset += field_type_offset_list[field_idx - 1];
		}

		// 计算数据在文件中的位置
		uint64_t data_offset = field_start_offset + field_offset_now_pos[field_idx] * sizeof(T);

		field_offset_now_pos[field_idx] ++;

		// 读取数据
		T value;
		if (field_data_buffer_pos[field_idx] + sizeof(T) >=  field_data_buffer_len[field_idx]) {
			ReadFixedLengthFieldDataBuffer(field_idx);
		}

		value =	util::GetDecodeFixed<T>(field_data_read_buffers[field_idx].data() + field_data_buffer_pos[field_idx]);
		field_data_buffer_pos[field_idx] += sizeof(T);
		field_data_now_pos[field_idx] += sizeof(T);

		return value;
	}

	// 读doc_id_list和doc_offset_list，在文件中是(doc_id_list[i],doc_offset_list[i])成对依次存放的
	void DocumentSSTableParser::ReadDocMsgListBuffer()
	{
		size_t singel_data_size = sizeof(doc_id_t) + sizeof(uint16_t);
		doc_msg_list_buffer_pos = 0;
		doc_msg_list_buffer_len = std::min(options->READ_DOCLIST_BUFFER_SIZE / singel_data_size,
			doc_count - doc_cnt_now) * singel_data_size;
		doc_msg_list_read_buffer.clear();
		doc_msg_list_read_buffer.resize(doc_msg_list_buffer_len);

		size_t read_pos = doc_msg_list_offset + doc_cnt_now * singel_data_size;
		if (!reader->fread(doc_msg_list_read_buffer.data(), doc_msg_list_buffer_len, read_pos))
		{
			std::cout << "read fail doc msg list buffer" << std::endl;
			exit(-1);
		}
	}

	void DocumentSSTableParser::ReadCSRBuffer()
	{
		size_t read_pos = tree_structure_offset + doc_offset_last * sizeof(uint16_t) + tree_structure_now_pos * sizeof(uint16_t);

		tree_structure_buffer_pos = 0;
		tree_structure_buffer_len = (std::min(options->READ_CSR_BUFFER_SIZE , metadata_offset - read_pos)) / sizeof(uint16_t) * sizeof(uint16_t);
		tree_structure_read_buffer.clear();
		tree_structure_read_buffer.resize(tree_structure_buffer_len);

		if (!reader->fread(tree_structure_read_buffer.data(), tree_structure_buffer_len, read_pos))
		{
			std::cout << "read fail csr buffer" << std::endl;
			exit(-1);
		}
	}

	void DocumentSSTableParser::ReadMetadataBuffer()
	{
		size_t singel_data_size = sizeof(uint16_t) + sizeof(uint16_t);
		size_t read_pos = metadata_offset + doc_offset_last * singel_data_size + metadata_now_pos * singel_data_size;

		metadata_buffer_pos = 0;
		metadata_buffer_len = std::min(options->READ_METADATA_BUFFER_SIZE , columnar_data_offset - read_pos) / singel_data_size * singel_data_size;
		metadata_read_buffer.clear();
		metadata_read_buffer.resize(metadata_buffer_len);

		if (!reader->fread(metadata_read_buffer.data(), metadata_buffer_len, read_pos))
		{
			std::cout << "read fail metadata buffer" << std::endl;
			exit(-1);
		}
	}

	void DocumentSSTableParser::ReadFixedLengthFieldDataBuffer(size_t field_idx)
	{
		// 计算字段数据在文件中的起始位置
		uint64_t field_start_offset = columnar_data_offset;
		if (field_idx > 0) {
			field_start_offset += field_type_offset_list[field_idx - 1];
		}

		// 计算剩余数据大小（定长字段没有offset表）
		size_t remaining_data_size = field_type_offset_list[field_idx] - ((field_idx > 0) ? field_type_offset_list[field_idx - 1] : 0) - field_data_now_pos[field_idx];
		size_t read_size = std::min(options->READ_FIELD_DATA_BUFFER_SIZE, remaining_data_size);

		field_data_buffer_pos[field_idx] = 0;
		field_data_buffer_len[field_idx] = read_size;
		field_data_read_buffers[field_idx].clear();
		field_data_read_buffers[field_idx].resize(read_size);

		// 计算读取位置
		size_t read_pos = field_start_offset + field_data_now_pos[field_idx];
		if (!reader->fread(field_data_read_buffers[field_idx].data(), read_size, read_pos))
		{
			std::cout << "read fail fixed length field data buffer" << std::endl;
			exit(-1);
		}
	}


	void DocumentSSTableParser::ReadVariableLengthFieldDataBuffer(size_t field_idx)
	{

		size_t read_size = std::min(options->READ_FIELD_DATA_BUFFER_SIZE, field_type_offset_list[field_idx] - ((field_idx > 0) ? field_type_offset_list[field_idx - 1] : 0) - field_type_count[field_idx] * sizeof(uint32_t) - field_data_now_pos[field_idx]);

		field_data_buffer_pos[field_idx] = 0;
		field_data_buffer_len[field_idx] = read_size;
		field_data_read_buffers[field_idx].clear();
		field_data_read_buffers[field_idx].resize(read_size);

		// 计算读取位置
		size_t read_pos = columnar_data_offset + ((field_idx > 0) ? field_type_offset_list[field_idx - 1] : 0) + field_type_count[field_idx] * sizeof(uint32_t) + field_data_now_pos[field_idx];
		if (!reader->fread(field_data_read_buffers[field_idx].data(), read_size, read_pos))
		{
			std::cout << "read fail field data buffer" << std::endl;
			exit(-1);
		}
	}

	void DocumentSSTableParser::ReadFieldOffsetBuffer(size_t field_idx)
	{
		// 计算字段数据在文件中的起始位置
		uint64_t field_start_offset = columnar_data_offset;
		if (field_idx > 0) {
			field_start_offset += field_type_offset_list[field_idx - 1];
		}

		// 计算offset表的大小
		size_t offset_table_size = field_type_count[field_idx] * sizeof(uint32_t);

		// 计算需要读取的offset大小
		size_t remaining_offset = offset_table_size - field_offset_now_pos[field_idx];
		size_t read_size = std::min(options->READ_FIELD_DATA_BUFFER_SIZE, remaining_offset);

		field_offset_buffer_pos[field_idx] = 0;
		field_offset_buffer_len[field_idx] = read_size;
		field_offset_read_buffers[field_idx].clear();
		field_offset_read_buffers[field_idx].resize(read_size);

		// 计算读取位置
		size_t read_pos = field_start_offset + field_offset_now_pos[field_idx];
		if (!reader->fread(field_offset_read_buffers[field_idx].data(), read_size, read_pos))
		{
			std::cout << "read fail field offset buffer" << std::endl;
			exit(-1);
		}

		field_offset_now_pos[field_idx] += read_size;
	}
}
