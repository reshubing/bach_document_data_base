#include "BACH/sstable/DocumentSSTableParser.h"
#include "BACH/utils/utils.h"
#include <iostream>
#include <limits>

namespace BACH
{
	DocumentSSTableParser::DocumentSSTableParser(FileReader* fileReader, std::shared_ptr<Options> options, std::shared_ptr<CollectionSchema> schema) :
		reader(fileReader),
		options(options),
		document_schema(schema),
		doc_id_begin(0),
		doc_id_end(0),
		doc_count(0),
		columnar_data_offset(0),
		columnar_data_offset_list_offset(0),
		doc_msg_list_offset(0),
		doc_msg_list_buffer_pos(0),
		doc_msg_list_buffer_len(0),
		doc_cnt_now(0),
		tree_structure_buffer_pos(0),
		tree_structure_buffer_len(0),
		tree_structure_now_pos(0),
		doc_offset_now(0)
	{
		// 读取文件末尾的偏移量信息
		// DocumentSSTableBuilder 在文件末尾写入各行的偏移量以及
		size_t field_num_in_doc_schema = document_schema->fields.size();
		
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
		field_mask_read_buffers.resize(field_num_in_doc_schema);
		field_mask_buffer_pos.resize(field_num_in_doc_schema, 0);
		field_mask_buffer_len.resize(field_num_in_doc_schema, 0);
		field_mask_now_pos.resize(field_num_in_doc_schema, 0);
		field_null_mask_now_value.resize(field_num_in_doc_schema, 0);
		
		size_t offset_info_size = 3 * sizeof(sstable_offset_t) + field_num_in_doc_schema * (sizeof(uint32_t) + sizeof(uint64_t) + sizeof(uint32_t) + sizeof(sstable_offset_t)) + sizeof(size_t); 
		// 3个偏移量+ field_num_in_doc_schema个字段的数据个数+ field_num_in_doc_schema个字段的数据部分长度+ field_num_in_doc_schema个字段包含null的数据个数+ field_num_in_doc_schema个字段的offset + doc_count
		size_t offset_pos = reader->file_size() - offset_info_size;



		std::string offset_buffer;
		offset_buffer.resize(offset_info_size);
		if (!reader->fread(offset_buffer.data(), offset_info_size, offset_pos))
		{
			std::cout << "read fail offsets" << std::endl;
			exit(-1);
		}

		size_t offset = 0;
		for (size_t i = 0; i < field_num_in_doc_schema; ++i) {
			field_type_count.push_back(util::GetDecodeFixed<uint32_t>(offset_buffer.data() + offset));
			offset += sizeof(uint32_t);
			field_data_len.push_back(util::GetDecodeFixed<uint64_t>(offset_buffer.data() + offset));
			offset += sizeof(uint64_t);
			field_type_include_null_count.push_back(util::GetDecodeFixed<uint32_t>(offset_buffer.data() + offset));
			offset += sizeof(uint32_t);
			field_type_offset_list.push_back(util::GetDecodeFixed<sstable_offset_t>(offset_buffer.data() + offset));
			offset += sizeof(sstable_offset_t);
		}

		tree_structure_offset = 0; // doc_msg_list总是从文件开始
		columnar_data_offset = util::GetDecodeFixed<sstable_offset_t>(offset_buffer.data() + offset);
		offset += sizeof(sstable_offset_t);
		doc_msg_list_offset = util::GetDecodeFixed<sstable_offset_t>(offset_buffer.data() + offset);
		offset += sizeof(sstable_offset_t);
		columnar_data_offset_list_offset = util::GetDecodeFixed<sstable_offset_t>(offset_buffer.data() + offset);
		offset += sizeof(sstable_offset_t);


		doc_count = util::GetDecodeFixed<size_t>(offset_buffer.data() + offset);
		offset += sizeof(size_t);
	}

	// std::shared_ptr<DocumentEntry> DocumentSSTableParser::getDocumentEntry(doc_id_t doc_id, time_t time) {
	// 	auto [doc_id_offset_begin, doc_id_offset_end] = getDocOffset(doc_id);
	// 	if(doc_id_offset_begin == std::numeric_limits<doc_offset_t>::max() && doc_id_offset_end == std::numeric_limits<doc_offset_t>::max()){
	// 		return nullptr;
	// 	}
	// 	// 根据doc_id_offset_begin和doc_id_offset_end读tree_structure行的数据
	// 	std::string tree_structure_string;
	// 	tree_structure_string.resize(doc_id_offset_end - doc_id_offset_begin);
	// 	if (!reader->fread(tree_structure_string.data(), tree_structure_string.size(), tree_structure_offset + doc_id_offset_begin)) {
	// 		return nullptr;
	// 	}
	// 	// 解析tree_structure_string
	// 	std::vector<tree_structure_t> tree_structure_list;
	// 	std::vector<field_type_t> field_type_list;
	// 	std::vector<field_value_pos_in_columnar_data_t> field_value_pos_in_columnar_data_list;
	// 	for (size_t i = 0; i < tree_structure_string.size(); i += sizeof(tree_structure_t) + sizeof(field_type_t) + sizeof(field_value_pos_in_columnar_data_t)) {
	// 		tree_structure_list.push_back(util::GetDecodeFixed<tree_structure_t>(tree_structure_string.data() + i));
	// 		field_type_list.push_back(util::GetDecodeFixed<field_type_t>(tree_structure_string.data() + i + sizeof(tree_structure_t)));
	// 		field_value_pos_in_columnar_data_list.push_back(util::GetDecodeFixed<field_value_pos_in_columnar_data_t>(tree_structure_string.data() + i + sizeof(tree_structure_t) + sizeof(field_type_t)));
	// 	}
	// 	// 根据tree_structure_list和field_type_list和field_value_pos_in_columnar_data_list构建DocumentEntry
	// 	std::shared_ptr<DocumentEntry> document_entry = std::make_shared<DocumentEntry>();
	// 	document_entry->doc_id = doc_id;
	// 	// 构建DocumentEntry
	// 	int len = tree_structure_list.size();
	// 	std::stack<std::pair<size_t, tree_structure_t>> json_tree_stack;
	// 	std::string json_content;
	// 	document_entry->json_field_pool.push_back(TreePointEntry{static_cast<uint16_t>(-1), static_cast<uint16_t>(0), static_cast<uint16_t>(0)});
	// 	json_tree_stack.push(std::make_pair(0, tree_structure_list[0]));
	// 	for (size_t i = 1; i < len; ++i) {
	// 		TreePointEntry json_tree_point_entry;
	// 		json_tree_point_entry.field_type_index = field_type_list[i];
	// 		FieldType field_type = document_schema->fields[field_type_list[i]].type;
	// 		if (tree_structure_list[i] == 0) {
	// 			json_tree_point_entry.begin = json_content.size();
	// 			switch (field_type) {
	// 				case FieldType::STRING:
	// 				case FieldType::ARRAY:
	// 				case FieldType::BINARY: {
	// 					json_content.append(getVariableLengthFieldValueByPosInColumnarData(field_type_list[i], field_value_pos_in_columnar_data_list[i], time));
	// 					break;
	// 				}
	// 				case FieldType::INT64: {
	// 					json_content.append(getFixedLengthFieldValueByPosInColumnarData<int64_t>(field_type_list[i], field_value_pos_in_columnar_data_list[i], time));
	// 					break;
	// 				}
	// 				case FieldType::INT32: {
	// 					json_content.append(getFixedLengthFieldValueByPosInColumnarData<int32_t>(field_type_list[i], field_value_pos_in_columnar_data_list[i], time));
	// 					break;
	// 				}
	// 				case FieldType::DOUBLE: {
	// 					json_content.append(getFixedLengthFieldValueByPosInColumnarData<double>(field_type_list[i], field_value_pos_in_columnar_data_list[i], time));
	// 					break;
	// 				}
	// 				case FieldType::BOOL: {
	// 					json_content.append(getFixedLengthFieldValueByPosInColumnarData<bool>(field_type_list[i], field_value_pos_in_columnar_data_list[i], time));
	// 					break;
	// 				}
	// 				case FieldType::TIMESTAMP: {
	// 					json_content.append(getFixedLengthFieldValueByPosInColumnarData<int64_t>(field_type_list[i], field_value_pos_in_columnar_data_list[i], time));
	// 					break;
	// 				}
	// 				case FieldType::UINT8: {
	// 					json_content.append(getFixedLengthFieldValueByPosInColumnarData<uint8_t>(field_type_list[i], field_value_pos_in_columnar_data_list[i], time));
	// 					break;
	// 				}
	// 				default: {
	// 					break;
	// 				}
	// 			}
	// 			json_tree_point_entry.end = json_content.size();
	// 		}
	// 		document_entry->json_field_pool.push_back(json_tree_point_entry);
	// 		size_t father_index = json_tree_stack.top().first;
	// 		document_entry->json_tree[father_index].push_back(document_entry->json_field_pool.size() - 1);
	// 		tree_structure_t now_tree_structure = json_tree_stack.top().second;
	// 		json_tree_stack.pop();
	// 		if(now_tree_structure > 1) {
	// 			json_tree_stack.push(std::make_pair(father_index, now_tree_structure - 1));
	// 		}
	// 		if(tree_structure_list[i] != 0) {
	// 			json_tree_stack.push(std::make_pair(document_entry->json_field_pool.size() - 1, tree_structure_list[i]));
	// 		}
	// 	}
	// 	document_entry->content = json_content;
	// 	return document_entry;
	// }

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
		doc_offset_now = util::GetDecodeFixed<doc_offset_t>(doc_msg_list_read_buffer.data() + doc_msg_list_buffer_pos);
		doc_msg_list_buffer_pos += sizeof(doc_offset_t);

		doc_cnt_now++;

		return true;
	}

	bool DocumentSSTableParser::getNextDocTreeStructure()
	{
		if (doc_cnt_now > doc_count)
		{
			return false;
		}

		tree_structure_now_pos = 0;
		now_doc_tree_structure.clear();
		now_doc_metadata.clear();

		for (size_t i = doc_offset_last; i < doc_offset_now; ++i)
		{
			if (tree_structure_buffer_pos >= tree_structure_buffer_len)
			{
				ReadTreeStructureBuffer();
			}
			now_doc_tree_structure.push_back(util::GetDecodeFixed<tree_structure_t>(tree_structure_read_buffer.data() + tree_structure_buffer_pos));
			tree_structure_buffer_pos += sizeof(tree_structure_t);
			field_type_t field_type = util::GetDecodeFixed<field_type_t>(tree_structure_read_buffer.data() + tree_structure_buffer_pos);
			tree_structure_buffer_pos += sizeof(field_type_t);
			field_value_pos_in_columnar_data_t field_pos = util::GetDecodeFixed<field_value_pos_in_columnar_data_t>(tree_structure_read_buffer.data() + tree_structure_buffer_pos);
			tree_structure_buffer_pos += sizeof(field_value_pos_in_columnar_data_t);
			now_doc_metadata.push_back(std::make_pair(field_type, field_pos));

			tree_structure_now_pos++;
		}
		now_doc_tree_structure_index = 0;

		return true;
	}

	bool DocumentSSTableParser::getNextNullMask(field_type_t field_id)
	{
		if (field_offset_now_pos[field_id] >= field_type_count[field_id]) {
			return false;
		}
		if (field_mask_now_pos[field_id] >= field_mask_buffer_len[field_id]) {
			ReadFieldNullMaskBuffer(field_id);
		}

		field_null_mask_now_value[field_id] = util::GetDecodeFixed<uint64_t>(field_null_mask_read_buffers[field_id].data() + field_null_mask_buffer_pos[field_id]);
		field_null_mask_buffer_pos[field_id] += sizeof(uint64_t);
		field_null_mask_now_pos[field_id]++;

		return true;
	}

	bool DocumentSSTableParser::getNextValueIsNull(field_type_t field_id)
	{
		bool flag = true;
		if (field_null_mask_cnt[field_id] == 0) {
			getNextNullMask(field_id);
		}

		if (field_null_mask_now_value[field_id] & (1 << (63 - field_null_mask_cnt[field_id]))) {
			flag = false;
		}

		field_null_mask_cnt[field_id]++;
		if(field_null_mask_cnt[field_id] == 64) {
			field_null_mask_cnt[field_id] = 0;
		}

		return flag;
	} 

	template<typename T>
	std::pair<bool, T> DocumentSSTableParser::getNextFieldValue(field_type_t field_id, time_t time)
	{
		// 检查字段索引是否有效
		if (field_id >= document_schema->fields.size()) {
			if constexpr (std::is_same_v<T, std::string>) {
				return std::make_pair(false, "");
			} else {
				return std::make_pair(false, T{});
			}
		}

		FieldType field_type = document_schema->fields[field_id].type;

		// 检查当前字段遍历的位置是否超过字段数据个数
		if (field_offset_now_pos[field_id] >= field_type_count[field_id]) {
			if constexpr (std::is_same_v<T, std::string>) {
				return std::make_pair(false, "");
			} else {
				return std::make_pair(false, T{});
			}
		}

		// 根据字段类型解析数据
		switch (field_type) {
			case FieldType::STRING:
			case FieldType::ARRAY:
			case FieldType::BINARY: {
				// 变长数据：需要读取offset表和实际数据，返回std::string
				if constexpr (std::is_same_v<T, std::string>) {
					return getNowVariableLengthFieldValue(field_id, time);
				} else {
					return std::make_pair(false, T{});
				}
			}
			case FieldType::INT64: {
				if constexpr (std::is_same_v<T, int64_t>) {
					return getFixedLengthFieldValue<int64_t>(field_id, time);
				} else {
					return std::make_pair(false, T{});
				}
			}
			case FieldType::INT32: {
				if constexpr (std::is_same_v<T, int32_t>) {
					return getFixedLengthFieldValue<int32_t>(field_id, time);
				} else {
					return std::make_pair(false, T{});
				}
			}
			case FieldType::DOUBLE: {
				if constexpr (std::is_same_v<T, double>) {
					return getFixedLengthFieldValue<double>(field_id, time);
				} else {
					return std::make_pair(false, T{});
				}
			}
			case FieldType::BOOL: {
				if constexpr (std::is_same_v<T, bool>) {
					return getFixedLengthFieldValue<bool>(field_id, time);
				} else {
					return std::make_pair(false, T{});
				}
			}
			case FieldType::TIMESTAMP: {
				if constexpr (std::is_same_v<T, int64_t>) {
					return getFixedLengthFieldValue<int64_t>(field_id, time);
				} else {
					return std::make_pair(false, T{});
				}
			}
			case FieldType::UINT8:
			case FieldType::GROUP: {
				if constexpr (std::is_same_v<T, uint8_t>) {
					return getFixedLengthFieldValue<uint8_t>(field_id, time);
				} else {
					return std::make_pair(false, T{});
				}
			}
			default:
				if constexpr (std::is_same_v<T, std::string>) {
					return std::make_pair(false, "");
				} else {
					return std::make_pair(false, T{});
				}
		}
	}

	// 获取特定位置的值
	template<typename T>
	std::pair<bool, T> DocumentSSTableParser::getSpecialPositionFieldValue(field_type_t field_id, field_value_pos_in_columnar_data_t pos, time_t time)
	{
		// 检查字段索引是否有效
		if (field_id >= document_schema->fields.size()) {
			return std::make_pair(false, T{});
		}

		FieldType field_type = document_schema->fields[field_id].type;

		switch (field_type) {
			case FieldType::STRING:
			case FieldType::ARRAY:
			case FieldType::BINARY: {
				// 变长字段：调用getVariableLengthFieldValueByPosInColumnarData
				if constexpr (std::is_same_v<T, std::string>) {
					return getVariableLengthFieldValueByPosInColumnarData(field_id, pos, time);
				} else {
					return std::make_pair(false, T{});
				}
			}
			case FieldType::INT64: {
				if constexpr (std::is_same_v<T, int64_t>) {
					return getFixedLengthFieldValueByPosInColumnarData<int64_t>(field_id, pos, time);
				} else {
					return std::make_pair(false, T{});
				}
			}
			case FieldType::INT32: {
				if constexpr (std::is_same_v<T, int32_t>) {
					return getFixedLengthFieldValueByPosInColumnarData<int32_t>(field_id, pos, time);
				} else {
					return std::make_pair(false, T{});
				}
			}
			case FieldType::DOUBLE: {
				if constexpr (std::is_same_v<T, double>) {
					return getFixedLengthFieldValueByPosInColumnarData<double>(field_id, pos, time);
				} else {
					return std::make_pair(false, T{});
				}
			}
			case FieldType::BOOL: {
				if constexpr (std::is_same_v<T, bool>) {
					return getFixedLengthFieldValueByPosInColumnarData<bool>(field_id, pos, time);
				} else {
					return std::make_pair(false, T{});
				}
			}
			case FieldType::TIMESTAMP: {
				if constexpr (std::is_same_v<T, int64_t>) {
					return getFixedLengthFieldValueByPosInColumnarData<int64_t>(field_id, pos, time);
				} else {
					return std::make_pair(false, T{});
				}
			}
			case FieldType::UINT8:
			case FieldType::GROUP: {
				if constexpr (std::is_same_v<T, uint8_t>) {
					return getFixedLengthFieldValueByPosInColumnarData<uint8_t>(field_id, pos, time);
				} else {
					return std::make_pair(false, T{});
				}
			}
			default: {
				return std::make_pair(false, T{});
			}
		}
	}

	// 获取变长字段的值
	std::pair<bool, std::string> DocumentSSTableParser::getNowVariableLengthFieldValue(field_type_t field_id, time_t time)
	{
		// 计算字段数据在文件中的起始位置
		sstable_offset_t field_start_offset = columnar_data_offset;
		if (field_id > 0) {
			field_start_offset += field_type_offset_list[field_id - 1];
		}

		// 读取offset表
		if (field_offset_buffer_pos[field_id] >= field_offset_buffer_len[field_id]) {
			ReadFieldOffsetBuffer(field_id);
		}

		// 从offset表中获取当前和下一个offset,此时field_id的列存数据范围为[field_offset_last_value[field_id], current_offset)
		sstable_offset_t current_offset = util::GetDecodeFixed<sstable_offset_t>(
			field_offset_read_buffers[field_id].data() + field_offset_buffer_pos[field_id] * sizeof(sstable_offset_t));

		field_offset_buffer_pos[field_id] += sizeof(sstable_offset_t);
		field_offset_now_pos[field_id] ++;

		size_t data_size = current_offset - field_offset_last_value[field_id];

		std::string data_result;
		// 读取实际数据
		while (field_data_buffer_pos[field_id] + data_size >=  field_data_buffer_len[field_id]) {
			data_result += field_data_read_buffers[field_id].substr(field_data_buffer_pos[field_id], field_data_buffer_len[field_id] - field_data_buffer_pos[field_id]);
			data_size -= field_data_buffer_len[field_id] - field_data_buffer_pos[field_id];
			field_data_now_pos[field_id] += field_data_buffer_len[field_id] - field_data_buffer_pos[field_id];
			ReadVariableLengthFieldDataBuffer(field_id);
		}

		if (data_size > 0) {
			data_result += field_data_read_buffers[field_id].substr(field_data_buffer_pos[field_id], data_size);
			field_data_now_pos[field_id] += data_size;
			field_data_buffer_pos[field_id] += data_size;
		}

		field_offset_last_value[field_id] = current_offset;

		// 如果这个字段是更新字段，则需要把时间戳提取出来
		if (document_schema->is_update_field[field_id]) {
			time_t update_time;
			memcpy(&update_time, data_result.data() + data_result.size() - sizeof(time_t), sizeof(time_t));
			if (update_time != 0 && update_time <= time) {
				return std::make_pair(false, "");
			}
		}
		data_result.resize(data_result.size() - sizeof(time_t));
		return std::make_pair(true, data_result);
	}

	// 获取变长字段的值通过pos在columnar_data中的位置
	std::pair<bool, std::string> DocumentSSTableParser::getVariableLengthFieldValueByPosInColumnarData(field_type_t field_id, field_value_pos_in_columnar_data_t field_value_pos_in_columnar_data, time_t time)
	{
		// 计算字段数据在文件中的起始位置
		sstable_offset_t field_start_offset = columnar_data_offset;
		if (field_id > 0) {
			field_start_offset += field_type_offset_list[field_id - 1];
		}

		// 读取offset表
		if (sizeof(sstable_offset_t) * (field_value_pos_in_columnar_data - field_offset_now_pos[field_id] + 1) > field_offset_buffer_len[field_id]) {
			ReadSpecialPositionFieldOffsetBuffer(field_id, field_value_pos_in_columnar_data == 0 ? 0 : field_value_pos_in_columnar_data - 1);
		}
		

		// 从offset表中获取当前和下一个offset,此时field_id的列存数据范围为[current_offset_begin, current_offset_end)
		sstable_offset_t current_offset_begin = field_value_pos_in_columnar_data == 0 ? 0 : util::GetDecodeFixed<sstable_offset_t>(
			field_offset_read_buffers[field_id].data() + sizeof(sstable_offset_t) * (field_value_pos_in_columnar_data -1 - field_offset_now_pos[field_id]));
		sstable_offset_t current_offset_end = util::GetDecodeFixed<sstable_offset_t>(
			field_offset_read_buffers[field_id].data() + sizeof(sstable_offset_t) * (field_value_pos_in_columnar_data - field_offset_now_pos[field_id]));


		std::string data_result;
		if (current_offset_begin - field_data_now_pos[field_id] >= field_data_buffer_len[field_id]) {
			ReadSpecialPositionVariableLengthFieldDataBuffer(field_id, current_offset_begin);
		}
		// 读取实际数据
		while (current_offset_end - field_data_now_pos[field_id] > field_data_buffer_len[field_id]) {
			auto buffer_pos = current_offset_begin - field_data_now_pos[field_id];
			data_result += field_data_read_buffers[field_id].substr(buffer_pos, field_data_buffer_len[field_id] - buffer_pos);
			current_offset_begin += field_data_buffer_len[field_id] - buffer_pos;
			ReadSpecialPositionVariableLengthFieldDataBuffer(field_id, current_offset_begin);
		}

		if (current_offset_begin != current_offset_end) {
			data_result += field_data_read_buffers[field_id].substr(current_offset_begin - field_data_now_pos[field_id], current_offset_end - current_offset_begin);
		}

		// 如果这个字段是更新字段，则需要把时间戳提取出来
		if (document_schema->is_update_field[field_id]) {
			time_t update_time;
			memcpy(&update_time, data_result.data() + data_result.size() - sizeof(time_t), sizeof(time_t));
			if (update_time != 0 && update_time <= time) {
				return std::make_pair(false, "");
			}
		}
		data_result.resize(data_result.size() - sizeof(time_t));
		return std::make_pair(true, data_result);
	}

	// 获取定长字段的值
	template<typename T>
	std::pair<bool, T> DocumentSSTableParser::getFixedLengthFieldValue(field_type_t field_id, time_t time)
	{
		// 计算字段数据在文件中的起始位置
		uint64_t field_start_offset = columnar_data_offset;
		if (field_id > 0) {
			field_start_offset += field_type_offset_list[field_id - 1];
		}

		// 计算数据在文件中的位置
		uint64_t data_offset = field_start_offset + field_offset_now_pos[field_id] * (document_schema->is_update_field[field_id] ? sizeof(T) + sizeof(time_t) : sizeof(T));

		field_offset_now_pos[field_id] ++;

		// 读取数据
		T value;
		if (document_schema->is_update_field[field_id]) {
			if (field_data_buffer_pos[field_id] + sizeof(T) + sizeof(time_t) >  field_data_buffer_len[field_id]) {
				ReadFixedLengthFieldDataBuffer(field_id);
			}
			value =	util::GetDecodeFixed<T>(field_data_read_buffers[field_id].data() + field_data_buffer_pos[field_id]);
			time_t update_time = util::GetDecodeFixed<time_t>(field_data_read_buffers[field_id].data() + field_data_buffer_pos[field_id] + sizeof(T));
			field_data_buffer_pos[field_id] += sizeof(T) + sizeof(time_t);
			field_data_now_pos[field_id] += sizeof(T) + sizeof(time_t);
			if (update_time != 0 && update_time <= time) {
				return std::make_pair(false, T{});
			}
		}
		else {
			if (field_data_buffer_pos[field_id] + sizeof(T) >  field_data_buffer_len[field_id]) {
				ReadFixedLengthFieldDataBuffer(field_id);
			}
			value =	util::GetDecodeFixed<T>(field_data_read_buffers[field_id].data() + field_data_buffer_pos[field_id]);
			field_data_buffer_pos[field_id] += sizeof(T);
			field_data_now_pos[field_id] += sizeof(T);
		}

		return std::make_pair(true, value);
	}

	// 获取定长字段的值通过pos在columnar_data中的位置，这个pos在columnar_data中的位置是从0开始计数的
	template<typename T>
	std::pair<bool, T> DocumentSSTableParser::getFixedLengthFieldValueByPosInColumnarData(field_type_t field_id, field_value_pos_in_columnar_data_t field_value_pos_in_columnar_data, time_t time)
	{
		// 计算字段数据在文件中的起始位置
		uint64_t field_start_offset = columnar_data_offset;
		if (field_id > 0) {
			field_start_offset += field_type_offset_list[field_id - 1];
		}

		// 读取在文件相应位置[field_value_pos_in_columnar_data]的数据
		T value;
		if (document_schema->is_update_field[field_id]) {
			size_t read_begin_pos = (sizeof(T) + sizeof(time_t)) * field_value_pos_in_columnar_data;
			if (read_begin_pos + (sizeof(T) + sizeof(time_t)) > field_data_now_pos[field_id] + field_data_buffer_len[field_id]) {
				ReadSpecialPositionFixedLengthFieldDataBuffer(field_id, read_begin_pos);
			}
			value =	util::GetDecodeFixed<T>(field_data_read_buffers[field_id].data() + read_begin_pos - field_data_now_pos[field_id]);
			time_t update_time = util::GetDecodeFixed<time_t>(field_data_read_buffers[field_id].data() + read_begin_pos - field_data_now_pos[field_id] + sizeof(T));
			if (update_time != 0 && update_time <= time) {
				return std::make_pair(false, T{});
			}
		}
		else {
			size_t read_begin_pos = sizeof(T) * field_value_pos_in_columnar_data;
			if (read_begin_pos + sizeof(T) > field_data_now_pos[field_id] + field_data_buffer_len[field_id]) {
				ReadSpecialPositionFixedLengthFieldDataBuffer(field_id, read_begin_pos);
			}
			value =	util::GetDecodeFixed<T>(field_data_read_buffers[field_id].data() + read_begin_pos - field_data_now_pos[field_id]);
		}

		return std::make_pair(true, value);
	}

	// 读doc_id_list和doc_offset_list，在文件中是(doc_id_list[i],doc_offset_list[i])成对依次存放的
	void DocumentSSTableParser::ReadDocMsgListBuffer()
	{
		size_t singel_data_size = sizeof(doc_id_t) + sizeof(doc_offset_t);
		doc_msg_list_buffer_pos = 0;
		doc_msg_list_buffer_len = std::min(options->READ_BUFFER_SIZE / singel_data_size,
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

	void DocumentSSTableParser::ReadFieldNullMaskBuffer(field_type_t field_id)
	{
		// 计算字段数据在文件中的起始位置
		uint64_t field_start_offset = columnar_data_offset;
		if (field_id > 0) {
			field_start_offset += field_type_offset_list[field_id - 1];
		}

		size_t read_size = std::min(options->READ_BUFFER_SIZE / sizeof(uint64_t), ((size_t)field_type_include_null_count[field_id] + 63) / 64  - field_mask_now_pos[field_id]) * sizeof(uint64_t);
		field_null_mask_buffer_pos[field_id] = 0;
		field_null_mask_buffer_len[field_id] = read_size;
		field_null_mask_read_buffers[field_id].clear();
		field_null_mask_read_buffers[field_id].resize(read_size);

		bool is_variable_length_data = (document_schema->fields[field_id].type == FieldType::STRING)
			|| (document_schema->fields[field_id].type == FieldType::ARRAY)
			|| (document_schema->fields[field_id].type == FieldType::BINARY);
		size_t read_pos = field_start_offset + field_data_len[field_id] + (is_variable_length_data ? (size_t)field_type_count[field_id] * sizeof(sstable_offset_t) : 0) + field_null_mask_now_pos[field_id];
		if (!reader->fread(field_null_mask_read_buffers[field_id].data(), read_size, read_pos))
		{
			std::cout << "read fail field mask buffer" << std::endl;
			exit(-1);
		}
	}

	void DocumentSSTableParser::ReadTreeStructureBuffer()
	{
		size_t singel_data_size = sizeof(tree_structure_t) + sizeof(field_type_t) + sizeof(field_value_pos_in_columnar_data_t);
		size_t read_pos = tree_structure_offset + doc_offset_last * singel_data_size + tree_structure_now_pos * singel_data_size;

		tree_structure_buffer_pos = 0;
		tree_structure_buffer_len = (std::min(options->READ_BUFFER_SIZE , columnar_data_offset - read_pos)) / singel_data_size * singel_data_size;
		tree_structure_read_buffer.clear();
		tree_structure_read_buffer.resize(tree_structure_buffer_len);

		if (!reader->fread(tree_structure_read_buffer.data(), tree_structure_buffer_len, read_pos))
		{
			std::cout << "read fail csr buffer" << std::endl;
			exit(-1);
		}
	}

	void DocumentSSTableParser::ReadFixedLengthFieldDataBuffer(field_type_t field_id)
	{
		// 计算字段数据在文件中的起始位置
		uint64_t field_start_offset = columnar_data_offset;
		if (field_id > 0) {
			field_start_offset += field_type_offset_list[field_id - 1];
		}

		// 计算总掩码大小(null掩码和对每层掩码的大小总和)
		size_t null_mask_size = ((size_t)field_type_include_null_count[field_id] + 63) / 64 * sizeof(uint64_t);
		size_t mask_size = null_mask_size + ((size_t)field_type_include_null_count[field_id] * (document_schema->high[field_id] - 1) + 63) / 64 * sizeof(uint64_t);

		// 计算剩余数据大小（定长字段没有offset表）
		size_t remaining_data_size = field_type_offset_list[field_id] - ((field_id > 0) ? field_type_offset_list[field_id - 1] : 0) - field_data_now_pos[field_id] - mask_size;
		size_t read_size = std::min(options->READ_BUFFER_SIZE, remaining_data_size);

		field_data_buffer_pos[field_id] = 0;
		field_data_buffer_len[field_id] = read_size;
		field_data_read_buffers[field_id].clear();
		field_data_read_buffers[field_id].resize(read_size);

		// 计算读取位置
		size_t read_pos = field_start_offset + field_data_now_pos[field_id];
		if (!reader->fread(field_data_read_buffers[field_id].data(), read_size, read_pos))
		{
			std::cout << "read fail fixed length field data buffer" << std::endl;
			exit(-1);
		}
	}

	void DocumentSSTableParser::ReadSpecialPositionFixedLengthFieldDataBuffer(field_type_t field_id, size_t read_begin_pos)
	{
		// 计算字段数据在文件中的起始位置
		uint64_t field_start_offset = columnar_data_offset;
		if (field_id > 0) {
			field_start_offset += field_type_offset_list[field_id - 1];
		}

		// 计算总掩码大小(null掩码和对每层掩码的大小总和)
		size_t null_mask_size = ((size_t)field_type_include_null_count[field_id] + 63) / 64 * sizeof(uint64_t);
		size_t mask_size = null_mask_size + ((size_t)field_type_include_null_count[field_id] * (document_schema->high[field_id] - 1) + 63) / 64 * sizeof(uint64_t);

		// 计算剩余数据大小（定长字段没有offset表）
		size_t remaining_data_size = field_type_offset_list[field_id] - ((field_id > 0) ? field_type_offset_list[field_id - 1] : 0) - read_begin_pos - mask_size;
		size_t read_size = std::min(options->READ_BUFFER_SIZE, remaining_data_size);

		field_data_now_pos[field_id] = read_begin_pos;
		field_data_buffer_len[field_id] = read_size;
		field_data_read_buffers[field_id].clear();
		field_data_read_buffers[field_id].resize(read_size);

		// 计算读取位置
		size_t read_pos = field_start_offset + read_begin_pos;
		if (!reader->fread(field_data_read_buffers[field_id].data(), read_size, read_pos))
		{
			std::cout << "read fail fixed length field data buffer" << std::endl;
			exit(-1);
		}
	}


	void DocumentSSTableParser::ReadVariableLengthFieldDataBuffer(field_type_t field_id)
	{
		// 计算总掩码大小(null掩码和对每层掩码的大小总和)
		size_t null_mask_size = ((size_t)field_type_include_null_count[field_id] + 63) / 64 * sizeof(uint64_t);
		size_t mask_size = null_mask_size + ((size_t)field_type_include_null_count[field_id] * (document_schema->high[field_id] - 1) + 63) / 64 * sizeof(uint64_t);

		size_t read_size = std::min(options->READ_BUFFER_SIZE, field_type_offset_list[field_id] - ((field_id > 0) ? field_type_offset_list[field_id - 1] : 0) - (size_t)field_type_count[field_id] * sizeof(sstable_offset_t) - field_data_now_pos[field_id] - mask_size);

		field_data_buffer_pos[field_id] = 0;
		field_data_buffer_len[field_id] = read_size;
		field_data_read_buffers[field_id].clear();
		field_data_read_buffers[field_id].resize(read_size);

		// 计算读取位置
		size_t read_pos = columnar_data_offset + ((field_id > 0) ? field_type_offset_list[field_id - 1] : 0) + field_data_now_pos[field_id];
		if (!reader->fread(field_data_read_buffers[field_id].data(), read_size, read_pos))
		{
			std::cout << "read fail field data buffer" << std::endl;
			exit(-1);
		}
	}

	void DocumentSSTableParser::ReadSpecialPositionVariableLengthFieldDataBuffer(field_type_t field_id, size_t read_begin_pos)
	{
		// 计算总掩码大小(null掩码和对每层掩码的大小总和)
		size_t null_mask_size = ((size_t)field_type_include_null_count[field_id] + 63) / 64 * sizeof(uint64_t);
		size_t mask_size = null_mask_size + ((size_t)field_type_include_null_count[field_id] * (document_schema->high[field_id] - 1) + 63) / 64 * sizeof(uint64_t);

		size_t read_size = std::min(options->READ_BUFFER_SIZE, field_type_offset_list[field_id] - ((field_id > 0) ? field_type_offset_list[field_id - 1] : 0) - (size_t)field_type_count[field_id] * sizeof(sstable_offset_t) - read_begin_pos - mask_size);

		field_data_now_pos[field_id] = read_begin_pos;
		field_data_buffer_len[field_id] = read_size;
		field_data_read_buffers[field_id].clear();
		field_data_read_buffers[field_id].resize(read_size);

		// 计算读取位置
		size_t read_pos = columnar_data_offset + ((field_id > 0) ? field_type_offset_list[field_id - 1] : 0) + field_data_now_pos[field_id];
		if (!reader->fread(field_data_read_buffers[field_id].data(), read_size, read_pos))
		{
			std::cout << "read fail field data buffer" << std::endl;
			exit(-1);
		}
	}	

	void DocumentSSTableParser::ReadFieldOffsetBuffer(field_type_t field_id)
	{
		// 计算字段数据在文件中的起始位置
		uint64_t field_start_offset = columnar_data_offset + field_data_len[field_id];
		if (field_id > 0) {
			field_start_offset += field_type_offset_list[field_id - 1];
		}

		size_t read_size = std::min(options->READ_BUFFER_SIZE / sizeof(sstable_offset_t), (size_t)field_type_count[field_id] - field_offset_now_pos[field_id]) * sizeof(sstable_offset_t);

		field_offset_buffer_pos[field_id] = 0;
		field_offset_buffer_len[field_id] = read_size;
		field_offset_read_buffers[field_id].clear();
		field_offset_read_buffers[field_id].resize(read_size);

		// 计算读取位置
		size_t read_pos = field_start_offset + field_offset_now_pos[field_id];
		if (!reader->fread(field_offset_read_buffers[field_id].data(), read_size, read_pos))
		{
			std::cout << "read fail field offset buffer" << std::endl;
			exit(-1);
		}
	}

	void DocumentSSTableParser::ReadSpecialPositionFieldOffsetBuffer(field_type_t field_id, size_t read_begin_pos)
	{
		// 计算字段数据在文件中的起始位置
		uint64_t field_start_offset = columnar_data_offset + field_data_len[field_id];
		if (field_id > 0) {
			field_start_offset += field_type_offset_list[field_id - 1];
		}

		size_t read_size = std::min(options->READ_BUFFER_SIZE / sizeof(sstable_offset_t), (size_t)field_type_count[field_id] - read_begin_pos) * sizeof(sstable_offset_t);

		field_offset_now_pos[field_id] = read_begin_pos;
		field_offset_buffer_len[field_id] = read_size;
		field_offset_read_buffers[field_id].clear();
		field_offset_read_buffers[field_id].resize(read_size);

		// 计算读取位置
		size_t read_pos = field_start_offset + field_offset_now_pos[field_id];
		if (!reader->fread(field_offset_read_buffers[field_id].data(), read_size, read_pos))
		{
			std::cout << "read fail field offset buffer" << std::endl;
			exit(-1);
		}
	}
	
	// 二分查找doc_id在doc_msg_list中的位置，找到doc_id的对应的树结构的offset
	std::pair<doc_offset_t, doc_offset_t> DocumentSSTableParser::getDocOffset(doc_id_t doc_id)
	{
		
		size_t left = 0;
		size_t right = doc_count - 1;
		size_t single_entry_size = sizeof(doc_id_t) + sizeof(doc_offset_t);

		while (left <= right) {
			size_t mid = (left + right) >> 1;
			size_t offset = doc_msg_list_offset + mid * single_entry_size;
			doc_id_t current_doc_id;
			if (!reader->fread(&current_doc_id, sizeof(doc_id_t), offset)) {
				return {std::numeric_limits<doc_offset_t>::max(), std::numeric_limits<doc_offset_t>::max()};
			}
			if (current_doc_id == doc_id) {
				doc_offset_t doc_id_offset_end;
				if (!reader->fread(&doc_id_offset_end, sizeof(doc_offset_t), offset + sizeof(doc_id_t))) {
					return {std::numeric_limits<doc_offset_t>::max(), std::numeric_limits<doc_offset_t>::max()};
				}
				if(mid == 0) 
				return {0, doc_id_offset_end};
				else {
					doc_offset_t doc_id_offset_begin;
					if (!reader->fread(&doc_id_offset_begin, sizeof(doc_offset_t), offset - sizeof(doc_offset_t))) {
						return {std::numeric_limits<doc_offset_t>::max(), std::numeric_limits<doc_offset_t>::max()};
					}
					return {doc_id_offset_begin, doc_id_offset_end};
				}
			} else if (current_doc_id < doc_id) {
				left = mid + 1;
			} else {
				right = mid - 1;
			}
		}
		return {std::numeric_limits<doc_offset_t>::max(), std::numeric_limits<doc_offset_t>::max()};
	}

	// 根据bitmap对bitmap中值为1的相应位对应的列存值进行过滤，如果不符合过滤条件，则直接将对应位的bitmap置为0
	template<typename T>
	void DocumentSSTableParser::filter_columnar_data_by_bitmap(field_type_t field_id, std::vector<uint64_t>& bitmap, ValueFilter<T>& value_filter, time_t time) 
	{
		size_t bitmap_size = bitmap.size();
		for (size_t i = 0; i < bitmap_size; i++) {
			if (bitmap[i] & (1 << (63 - i % 64))) {
				auto [success, value] = getSpecialPositionFieldValue<T>(field_id, i, time);
				if (success && !value_filter.is_filter(value)) {
					bitmap[i] &= ~(1 << (63 - i % 64));
				}
			}
		}
	}

	// 获得field_id属性的所有null掩码，掩码存放在bitmap中，不需要对bitmap进行初始化，因为函数内会重新resize
	void DocumentSSTableParser::get_all_null_mask_for_field_id(field_type_t field_id, std::vector<uint64_t>& bitmap) {
		bool is_variable_length_data = (document_schema->fields[field_id].type == FieldType::STRING) 
			|| (document_schema->fields[field_id].type == FieldType::ARRAY)
			|| (document_schema->fields[field_id].type == FieldType::BINARY);
		size_t read_pos = columnar_data_offset  // 列存数据的offset
			+ (field_id == 0 ? 0 : field_type_offset_list[field_id - 1]) // 字段0的列存数据+字段1的列存数据+...+字段field-1的列存数据
			+ field_data_len[field_id] + (is_variable_length_data ? (size_t)field_type_count[field_id] * sizeof(sstable_offset_t) : 0);// 字段x的列存数据长度+字段x的offset表长度(如果是定长字段则为0，因为无offset)
		size_t bitmap_len = ((size_t)field_type_include_null_count[field_id] + 63) / 64;
		if (bitmap_len == 0) {
			return;
		}
		size_t read_size = bitmap_len * sizeof(uint64_t);
		std::string null_mask_string;
		if (!reader->fread(null_mask_string.data(), read_size, read_pos))
		{
			std::cout << "read fail field mask buffer" << std::endl;
			exit(-1);
		}
		bitmap.resize(bitmap_len, 0);
		// r_off 代表开头的0填充量，因为一个无论多长的bitmap，都是右边对齐的，所以左边用r_off个0填充（也就是在bitmap[0]进行填充）
		size_t r_off = (64 - ((size_t)field_type_include_null_count[field_id] % 64)) % 64; // 右移offset
		size_t l_off = 64 - r_off; // 左移offset
		uint64_t last_value = 0;
		for (size_t i = 0; i < bitmap_len; i++) {
			uint64_t current = util::GetDecodeFixed<uint64_t>(null_mask_string.data() + i * sizeof(uint64_t));
			bitmap[i] |= last_value << l_off;
			bitmap[i] |= current >> r_off;
			last_value = current;
		}
	}

	// 获得field_id属性的对第k层的mask掩码(k从1开始，也就是最顶层doc层是1)，掩码存放在bitmap中，不需要对bitmap进行初始化，因为函数内会重新resize
	void DocumentSSTableParser::get_kth_mask_for_field_id(field_type_t field_id, std::vector<uint64_t>& bitmap, size_t k) {
		bool is_variable_length_data = (document_schema->fields[field_id].type == FieldType::STRING) 
			|| (document_schema->fields[field_id].type == FieldType::ARRAY)
			|| (document_schema->fields[field_id].type == FieldType::BINARY);
		size_t mask_start_pos = ((k - 1) * (size_t)field_type_include_null_count[field_id]) / 64;
		size_t mask_end_pos = (k * (size_t)field_type_include_null_count[field_id] - 1) / 64;
		size_t read_pos = columnar_data_offset  // 列存数据的offset
			+ (field_id == 0 ? 0 : field_type_offset_list[field_id - 1]) // 字段0的列存数据+字段1的列存数据+...+字段field-1的列存数据
			+ field_data_len[field_id] + (is_variable_length_data ? (size_t)field_type_count[field_id] * sizeof(sstable_offset_t) : 0)
			+ ((size_t)field_type_include_null_count[field_id] + 63) / 64 * sizeof(uint64_t);
		size_t read_size = (mask_end_pos - mask_start_pos + 1) * sizeof(uint64_t);
		// 获取x到lca的mask掩码
		std::string mask_string;
		if (!reader->fread(mask_string.data(), read_size, read_pos))
		{
			std::cout << "read fail field mask buffer" << std::endl;
			exit(-1);
		}
		size_t bitmap_len = ((size_t)field_type_include_null_count[field_id] + 63) / 64;
		bitmap.resize(bitmap_len, 0);
		// off 是读取的第0个块，从最低位到off位是有效位，其他的都无效该扔掉
		size_t off = 64 - (((k - 1) * (size_t)field_type_include_null_count[field_id]) % 64);
		// zero_off 代表的是bitmap右对齐，第0个块的0填充量
		size_t zero_off = (64 - ((size_t) field_type_include_null_count[field_id] % 64)) % 64;

		uint64_t last_value = util::GetDecodeFixed<uint64_t>(mask_string.data());
		bitmap[0] = (last_value << (64 - off)) >> zero_off;

		if (64 - off >= zero_off) {
			last_value = 0;
			size_t r_off = (off + zero_off) % 64;
			size_t l_off = 64 - r_off;
			for (size_t i = 0; i < bitmap_len; i++) {
				uint64_t current = (i < mask_end_pos - mask_start_pos) ? util::GetDecodeFixed<uint64_t>(mask_string.data() + (i + 1) * sizeof(uint64_t)) : 0;
				bitmap[i] |= last_value << l_off;
				bitmap[i] |= current >> r_off;
				last_value = current;
			}
		}
		else {
			size_t l_off = 128 - off - zero_off;
			size_t r_off = 64 - l_off;
			for (size_t i = 1; i < bitmap_len; i++) {
				uint64_t current = util::GetDecodeFixed<uint64_t>(mask_string.data() + i * sizeof(uint64_t));
				bitmap[i] |= last_value << l_off;
				bitmap[i] |= current >> r_off;
				last_value = current;
			}
		}
	}

	// 现在把x到y的过滤抽象成一个x先到lca的过滤，然后lca进行同步，然后再进行y到lca的过滤，这个函数是x到lca的过滤
	template<typename T>
	std::vector<uint64_t> DocumentSSTableParser::filter_columnar_data_by_bitmap_from_x_to_lca(field_type_t field_id_x, field_type_t field_id_lca, std::vector<uint64_t>& bitmap_x, ValueFilter<T>& value_filter, time_t time) {
			// 初始的bitmap是x的bitmap，不包括null，此时bitmap长度为x属性列存的个数（不包含null）
			//        |
			//        | 经过x属性的null掩码的到包含null的bitmap
			//        |
			// bitmap_x_include_null，此时bitmap长度为x属性中null掩码的长度(也和掩码长度一致)
			//        |
			//        | 经过x属性的mask的到包含mask的bitmap
			//        |
			// bitmap_lca，此时bitmap长度是lca属性中mask的长度（包含null）

		// 处始bitmap经过过滤的到bitmap_x
		filter_columnar_data_by_bitmap(field_id_x, bitmap_x, value_filter, time);

		// 直接读x属性的null掩码
		std::vector<uint64_t> bitmap_x_include_null;
		get_all_null_mask_for_field_id(field_id_x, bitmap_x_include_null);

		// 进行pdep操作获得bitmap_x_include_null，bitmap_x_include_null一开始是null掩码，然后原地更新成了包含null的bitmap_x_include_null
		util::bitmap_pdep(bitmap_x, bitmap_x_include_null, bitmap_x_include_null);

		// 读取x字段的对lca层的mask掩码
		size_t lca_high = document_schema->high[field_id_lca];
		std::vector<uint64_t> bitmap_mask_low;
		get_kth_mask_for_field_id(field_id_x, bitmap_mask_low, lca_high);
		// 根据bitmap_mask_low(ml)生成bitmap_mask_high(mh)
		std::vector<uint64_t> bitmap_mask_high;
		util::bitmap_get_mh_from_ml(bitmap_mask_low, bitmap_mask_high);

		std::vector<uint64_t> temp_res(bitmap_mask_low.size());

		// 一系列操作将bitmap_x_include_null变为bitmap_lca
		// 1. bitmap_x_include_null与bitmap_mask_high进行或操作 res = bitmap_x | mh
		util::bitmap_or(bitmap_x_include_null, bitmap_mask_high, temp_res);
		// 2. 将temp_res与bitmap_mask_low进行相减操作 res = res - ml
		util::bitmap_sub(temp_res, bitmap_mask_low, temp_res);
		// 3. 将temp_res与bitmap_x_include_null进行或操作 res = res | bitmap_x
		util::bitmap_or(temp_res, bitmap_x_include_null, temp_res);
		// 4. 新建bitmap_lca,bitmap_lca = PEXT(res, mh)
		std::vector<uint64_t> bitmap_lca;
		util::bitmap_pext(temp_res, bitmap_mask_high, bitmap_lca);
		
		return std::move(bitmap_lca);
	}

	// 现在把x到y的过滤抽象成一个x先到lca的过滤，然后lca进行同步，然后再进行y到lca的过滤，这个函数是lca到y的过滤
	std::vector<uint64_t> DocumentSSTableParser::filter_columnar_data_by_bitmap_from_lca_to_y(field_type_t field_id_lca, field_type_t field_id_y, std::vector<uint64_t>& bitmap_lca) {
			// bitmap_lca_include_null，此时bitmap长度为lca属性中null掩码的长度(也和掩码长度一致)
			//        |
			//        | 经过y属性到包含lca的mask的bitmap
			//        |
			// bitmap_y_include_null，此时bitmap长度是y属性中null掩码的长度（包含null）


		// 读取y字段的对lca层的mask掩码
		size_t lca_high = document_schema->high[field_id_lca];
		std::vector<uint64_t> bitmap_mask_low;
		get_kth_mask_for_field_id(field_id_y, bitmap_mask_low, lca_high);

		std::vector<uint64_t> bitmap_y_include_null;
		// 一系列操作将bitmap_lca变为bitmap_y_include_null
		// 1. bitmap_lca与bitmap_mask_low进行PDEP操作得到res_low， 即 res_low = PDEP(bitmap_lca, bitmap_mask_low)
		util::bitmap_pdep(bitmap_lca, bitmap_mask_low, bitmap_y_include_null);
		// 2. bitmap_lca与bitmap_mask_low - 1 进行PDEP操作得到res_high， 即 res_high = PDEP(bitmap_lca, bitmap_mask_low - 1)
		size_t index = bitmap_mask_low.size() - 1;
		// 将bitmap_mask_low从后往前找到第一个大于0的值然后减1，从而得到bitmap_mask_low - 1
		while (1) {
			if(bitmap_mask_low[index] > 0) {
				bitmap_mask_low[index]--;
				break;
			}
			index--;
		}
		// 把bitmap_mask_low复用为res_high
		util::bitmap_pdep(bitmap_lca, bitmap_mask_low, bitmap_mask_low);
		// 3. 将res_low与res_high进行相减操作得到bitmap_y_include_null， 即 bitmap_y_include_null = res_high - res_low
		util::bitmap_sub(bitmap_mask_low, bitmap_y_include_null, bitmap_y_include_null);

		// final: 将bitmap_y_include_null与bitmap_y_null_mask做PEXT操作得到bitmap_y
		std::vector<uint64_t> bitmap_y, bitmap_y_null_mask;
		get_all_null_mask_for_field_id(field_id_y, bitmap_y_null_mask);
		util::bitmap_pext(bitmap_y_include_null, bitmap_y_null_mask, bitmap_y);

		return std::move(bitmap_y);
	}

	// 获取指定doc_id的文档条目（简化实现，仅用于内存层测试）
	std::shared_ptr<DocumentEntry> DocumentSSTableParser::getDocumentEntry(doc_id_t doc_id)
	{
		// TODO: 实现完整的从SSTable读取DocumentEntry的逻辑
		// 当前仅支持内存层，磁盘层的文档查询待实现
		return nullptr;
	}

	// 显式实例化模板函数
	template std::pair<bool, bool> DocumentSSTableParser::getNextFieldValue<bool>(field_type_t, time_t);
	template std::pair<bool, uint8_t> DocumentSSTableParser::getNextFieldValue<uint8_t>(field_type_t, time_t);
	template std::pair<bool, int32_t> DocumentSSTableParser::getNextFieldValue<int32_t>(field_type_t, time_t);
	template std::pair<bool, int64_t> DocumentSSTableParser::getNextFieldValue<int64_t>(field_type_t, time_t);
	template std::pair<bool, double> DocumentSSTableParser::getNextFieldValue<double>(field_type_t, time_t);
	template std::pair<bool, std::string> DocumentSSTableParser::getNextFieldValue<std::string>(field_type_t, time_t);

	template std::pair<bool, uint8_t> DocumentSSTableParser::getSpecialPositionFieldValue<uint8_t>(field_type_t, field_value_pos_in_columnar_data_t, time_t);
}
