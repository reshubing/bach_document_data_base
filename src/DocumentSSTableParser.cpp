#include "BLEND/sstable/DocumentSSTableParser.h"
#include "BLEND/db/Transaction.h"
#include "BLEND/utils/utils.h"
#include <iostream>
#include <limits>
#include <stack>
#include <cstdio>

namespace BLEND
{
	DocumentSSTableParser::DocumentSSTableParser(FileReader* fileReader, std::shared_ptr<Options> options,
		std::shared_ptr<CollectionSchema> schema,
		std::shared_ptr<const SstableFileLayout> cached_layout,
		FileMetaData* metadata) :
		reader(fileReader),
		options(options),
		document_schema(schema),
		metadata(metadata),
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
			tree_structure_cursor(0),
			tree_structure_now_pos(0),
		doc_offset_now(0),
		doc_delete_ts_now(0)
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
		field_null_mask_read_buffers.resize(field_num_in_doc_schema);
		field_null_mask_buffer_pos.resize(field_num_in_doc_schema, 0);
		field_null_mask_buffer_len.resize(field_num_in_doc_schema, 0);
		field_null_mask_now_pos.resize(field_num_in_doc_schema, 0);
		field_null_mask_now_value.resize(field_num_in_doc_schema, 0);
		field_null_mask_cnt.resize(field_num_in_doc_schema, 0);
		if (cached_layout && cached_layout->fields.size() == field_num_in_doc_schema) {
			field_type_count.reserve(field_num_in_doc_schema);
			field_data_len.reserve(field_num_in_doc_schema);
			field_type_include_null_count.reserve(field_num_in_doc_schema);
			field_type_offset_list.reserve(field_num_in_doc_schema);
			for (const auto& field : cached_layout->fields) {
				field_type_count.push_back(field.value_count);
				field_data_len.push_back(field.data_len);
				field_type_include_null_count.push_back(field.include_null_count);
				field_type_offset_list.push_back(field.offset);
			}
			tree_structure_offset = 0;
			columnar_data_offset = cached_layout->columnar_data_offset;
			doc_msg_list_offset = cached_layout->doc_msg_list_offset;
			columnar_data_offset_list_offset = cached_layout->columnar_data_offset_list_offset;
			doc_count = cached_layout->doc_count;
			return;
		}
		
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
		doc_delete_ts_now = util::GetDecodeFixed<time_t>(doc_msg_list_read_buffer.data() + doc_msg_list_buffer_pos);
		doc_msg_list_buffer_pos += sizeof(time_t);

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

		// The tree cursor is advanced independently of the document-message
		// cursor.  This is important when a caller skips a document: decoding
		// the next selected document must start at its own absolute offset.
		if (tree_structure_cursor > doc_offset_last) {
			// A caller may request the same document twice; do not move backwards
			// or reinterpret already-consumed bytes as a new document.
			return false;
		}
		if (tree_structure_cursor < doc_offset_last) {
			// This can only happen when a caller advanced doc messages without
			// consuming the previous tree.  Keep the stream aligned by skipping
			// that stale range before decoding the current document.
			tree_structure_cursor = doc_offset_last;
			tree_structure_buffer_pos = tree_structure_buffer_len;
		}

		static constexpr size_t triple_size = sizeof(tree_structure_t) +
			sizeof(field_type_t) + sizeof(field_value_pos_in_columnar_data_t);
		for (uint64_t i = tree_structure_cursor; i < doc_offset_now; ++i)
		{
			if (tree_structure_buffer_pos >= tree_structure_buffer_len)
			{
				ReadTreeStructureBuffer();
			}
			if (tree_structure_buffer_pos + triple_size > tree_structure_buffer_len) {
				return false;
			}
			now_doc_tree_structure.push_back(util::GetDecodeFixed<tree_structure_t>(tree_structure_read_buffer.data() + tree_structure_buffer_pos));
			tree_structure_buffer_pos += sizeof(tree_structure_t);
			field_type_t field_type = util::GetDecodeFixed<field_type_t>(tree_structure_read_buffer.data() + tree_structure_buffer_pos);
			tree_structure_buffer_pos += sizeof(field_type_t);
			field_value_pos_in_columnar_data_t field_pos = util::GetDecodeFixed<field_value_pos_in_columnar_data_t>(tree_structure_read_buffer.data() + tree_structure_buffer_pos);
			tree_structure_buffer_pos += sizeof(field_value_pos_in_columnar_data_t);
			now_doc_metadata.push_back(std::make_pair(field_type, field_pos));

			tree_structure_now_pos++;
			tree_structure_cursor++;
		}
		now_doc_tree_structure_index = 0;

		return true;
	}

	bool DocumentSSTableParser::skipNextDocTreeStructure()
	{
		if (doc_cnt_now == 0 || doc_cnt_now > doc_count || tree_structure_cursor > doc_offset_now) {
			return false;
		}

		static constexpr size_t triple_size = sizeof(tree_structure_t) +
			sizeof(field_type_t) + sizeof(field_value_pos_in_columnar_data_t);
		const uint64_t target = doc_offset_now;
		while (tree_structure_cursor < target) {
			if (tree_structure_buffer_pos >= tree_structure_buffer_len) {
				ReadTreeStructureBuffer();
			}
			if (tree_structure_buffer_pos + triple_size > tree_structure_buffer_len) return false;
			const uint64_t available = (tree_structure_buffer_len - tree_structure_buffer_pos) / triple_size;
			if (available == 0) return false;
			const uint64_t advance = std::min<uint64_t>(available, target - tree_structure_cursor);
			tree_structure_buffer_pos += static_cast<size_t>(advance * triple_size);
			tree_structure_cursor += advance;
		}
		tree_structure_now_pos = static_cast<size_t>(target - doc_offset_last);
		now_doc_tree_structure.clear();
		now_doc_metadata.clear();
		now_doc_tree_structure_index = 0;
		return true;
	}

	bool DocumentSSTableParser::getNextNullMask(field_type_t field_id)
	{
		// The null mask is indexed by include-null occurrences and is stored as
		// 64-bit words. field_type_count counts only non-null column values and
		// therefore cannot be used as the end condition (notably for optional
		// ol_delivery_d, where many occurrences are null).
		const size_t mask_words =
			(static_cast<size_t>(field_type_include_null_count[field_id]) + 63) / 64;
		if (field_null_mask_now_pos[field_id] >= mask_words) {
			return false;
		}
		if (field_null_mask_buffer_pos[field_id] >= field_null_mask_buffer_len[field_id]) {
			ReadFieldNullMaskBuffer(field_id);
		}

		field_null_mask_now_value[field_id] = util::GetDecodeFixed<uint64_t>(field_null_mask_read_buffers[field_id].data() + field_null_mask_buffer_pos[field_id]);
		field_null_mask_buffer_pos[field_id] += sizeof(uint64_t);
		field_null_mask_now_pos[field_id]++;

		return true;
	}

	bool DocumentSSTableParser::getNextValueIsNull(field_type_t field_id)
	{
		// 边界检查
		if (field_id >= field_null_mask_cnt.size()) {
			return true;  // 字段不存在，返回null
		}

		bool flag = true;
		if (field_null_mask_cnt[field_id] == 0) {
			getNextNullMask(field_id);
		}

		if (field_null_mask_now_value[field_id] & (1ULL << (63 - field_null_mask_cnt[field_id]))) {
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

		// null叶子：列存中没有它的位置，pos为INF。直接返回不可读，
		// 上层（文档重建 getDocumentEntry / 点读）据此将该字段视为null（空），
		// 绝不能拿INF去索引列存（否则越界读盘失败）。
		if (pos == std::numeric_limits<field_value_pos_in_columnar_data_t>::max()) {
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
		// 注意：field_offset_buffer_pos 与 field_offset_buffer_len 均以「字节」为单位
		// （见 ReadFieldOffsetBuffer：buffer_len=read_size 字节，且此处每次 += sizeof），
		// 故直接用 buffer_pos 作字节偏移，切勿再乘 sizeof(sstable_offset_t)（会 8 倍放大越界）。
		sstable_offset_t current_offset = util::GetDecodeFixed<sstable_offset_t>(
			field_offset_read_buffers[field_id].data() + field_offset_buffer_pos[field_id]);

		field_offset_buffer_pos[field_id] += sizeof(sstable_offset_t);
		field_offset_now_pos[field_id] ++;

		size_t data_size = current_offset - field_offset_last_value[field_id];

		std::string data_result;
		// 读取实际数据
		// 用 '>' 而非 '>='：当本值恰好在缓冲区边界处结束（data_size == 可用字节数）时，
		// 应直接由下面的 if(data_size>0) 读完剩余字节，不再进入循环。
		// 若用 '>='，则在读到某字段列存区最后一个值且其正好填满缓冲区时，
		// 消费后 data_size=0、field_data_now_pos==field_data_len，
		// ReadVariableLengthFieldDataBuffer 算出 read_size=0 → buffer_len=0，
		// 条件 0+0>=0 恒真，循环体全为 0 字节操作并反复 fread(0)，导致 compaction 线程死循环。
		while (field_data_buffer_pos[field_id] + data_size > field_data_buffer_len[field_id]) {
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

		if (data_result.size() < sizeof(time_t)) {
			// 数据不足以容纳时间戳，视为空值（与姊妹函数
			// getVariableLengthFieldValueByPosInColumnarData 保持一致）：
			// 若不加此保护，下面的 memcpy 会从 data()-负偏移 处越界读，
			// 且 resize(size()-sizeof(time_t)) 因无符号回绕变成巨值 → 崩溃。
			return std::make_pair(true, std::string());
		}

		// 如果这个字段是更新字段，则需要把时间戳提取出来
		if (true) {
			time_t update_time;
			memcpy(&update_time, data_result.data() + data_result.size() - sizeof(time_t), sizeof(time_t));
			if (update_time != 0 && update_time <= time) {
				return std::make_pair(false, "");
			}
			data_result.resize(data_result.size() - sizeof(time_t));
		}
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
		size_t offset_begin_pos = field_value_pos_in_columnar_data == 0 ? 0 : field_value_pos_in_columnar_data - 1;
		if (offset_begin_pos < field_offset_now_pos[field_id] ||
			sizeof(sstable_offset_t) * (field_value_pos_in_columnar_data - field_offset_now_pos[field_id] + 1) > field_offset_buffer_len[field_id]) {
			ReadSpecialPositionFieldOffsetBuffer(field_id, offset_begin_pos);
		}


		// 从offset表中获取当前和下一个offset,此时field_id的列存数据范围为[current_offset_begin, current_offset_end)
		sstable_offset_t current_offset_begin = field_value_pos_in_columnar_data == 0 ? 0 : util::GetDecodeFixed<sstable_offset_t>(
			field_offset_read_buffers[field_id].data() + sizeof(sstable_offset_t) * (field_value_pos_in_columnar_data -1 - field_offset_now_pos[field_id]));
		sstable_offset_t current_offset_end = util::GetDecodeFixed<sstable_offset_t>(
			field_offset_read_buffers[field_id].data() + sizeof(sstable_offset_t) * (field_value_pos_in_columnar_data - field_offset_now_pos[field_id]));

		std::string data_result;
		if (current_offset_begin < field_data_now_pos[field_id] ||
			current_offset_begin - field_data_now_pos[field_id] >= field_data_buffer_len[field_id]) {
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

		if (data_result.size() < sizeof(time_t)) {
			// 数据不足以容纳时间戳，视为空值
			return std::make_pair(true, std::string());
		}

		// 如果这个字段是更新字段，则需要把时间戳提取出来
		if (true) {
			time_t update_time;
			memcpy(&update_time, data_result.data() + data_result.size() - sizeof(time_t), sizeof(time_t));
			if (update_time != 0 && update_time <= time) {
				return std::make_pair(false, "");
			}
			data_result.resize(data_result.size() - sizeof(time_t));
		}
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
		uint64_t data_offset = field_start_offset + field_offset_now_pos[field_id] * (true ? sizeof(T) + sizeof(time_t) : sizeof(T));

		field_offset_now_pos[field_id] ++;

		// 读取数据
		T value;
		if (true) {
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
		if (true) {
			size_t read_begin_pos = (sizeof(T) + sizeof(time_t)) * field_value_pos_in_columnar_data;
			if (read_begin_pos < field_data_now_pos[field_id] ||
				read_begin_pos + (sizeof(T) + sizeof(time_t)) > field_data_now_pos[field_id] + field_data_buffer_len[field_id]) {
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
			if (read_begin_pos < field_data_now_pos[field_id] ||
				read_begin_pos + sizeof(T) > field_data_now_pos[field_id] + field_data_buffer_len[field_id]) {
				ReadSpecialPositionFixedLengthFieldDataBuffer(field_id, read_begin_pos);
			}
			value =	util::GetDecodeFixed<T>(field_data_read_buffers[field_id].data() + read_begin_pos - field_data_now_pos[field_id]);
		}

		return std::make_pair(true, value);
	}

	// 读doc_id_list和doc_offset_list，在文件中是(doc_id_list[i],doc_offset_list[i])成对依次存放的
	void DocumentSSTableParser::ReadDocMsgListBuffer()
	{
		size_t singel_data_size = sizeof(doc_id_t) + sizeof(doc_offset_t) + sizeof(time_t);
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

		size_t read_size = std::min(options->READ_BUFFER_SIZE / sizeof(uint64_t), ((size_t)field_type_include_null_count[field_id] + 63) / 64  - field_null_mask_now_pos[field_id]) * sizeof(uint64_t);
		field_null_mask_buffer_pos[field_id] = 0;
		field_null_mask_buffer_len[field_id] = read_size;
		field_null_mask_read_buffers[field_id].clear();
		field_null_mask_read_buffers[field_id].resize(read_size);

		bool is_variable_length_data = (document_schema->fields[field_id].type == FieldType::STRING)
			|| (document_schema->fields[field_id].type == FieldType::ARRAY)
			|| (document_schema->fields[field_id].type == FieldType::BINARY);
		size_t read_pos = field_start_offset + field_data_len[field_id] + (is_variable_length_data ? (size_t)field_type_count[field_id] * sizeof(sstable_offset_t) : 0) + field_null_mask_now_pos[field_id] * sizeof(uint64_t);
		if (!reader->fread(field_null_mask_read_buffers[field_id].data(), read_size, read_pos))
		{
			std::cout << "read fail field mask buffer" << std::endl;
			exit(-1);
		}
	}

	void DocumentSSTableParser::ReadTreeStructureBuffer()
	{
		size_t singel_data_size = sizeof(tree_structure_t) + sizeof(field_type_t) + sizeof(field_value_pos_in_columnar_data_t);
		size_t read_pos = tree_structure_offset + tree_structure_cursor * singel_data_size;

		tree_structure_buffer_pos = 0;
		tree_structure_buffer_len = (std::min(options->READ_BUFFER_SIZE , columnar_data_offset - read_pos)) / singel_data_size * singel_data_size;
		tree_structure_read_buffer.clear();
		tree_structure_read_buffer.resize(tree_structure_buffer_len);

		if (!reader->fread(tree_structure_read_buffer.data(), tree_structure_buffer_len, read_pos))
		{
			std::cout << "read fail dfs buffer" << std::endl;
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

		// 数据区长度直接用已正确存储的 field_data_len（避免依赖 mask 字节数推算而下溢）。
		size_t remaining_data_size = (size_t)field_data_len[field_id] - field_data_now_pos[field_id];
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

		// 数据区长度直接用已正确存储的 field_data_len（避免依赖 mask 字节数推算而下溢）。
		size_t remaining_data_size = (size_t)field_data_len[field_id] - read_begin_pos;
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
		// 变长字段的数据区长度同样直接用 field_data_len（数据区在 offset 表/掩码之前）。
		size_t read_size = std::min(options->READ_BUFFER_SIZE, (size_t)field_data_len[field_id] - field_data_now_pos[field_id]);

		field_data_buffer_pos[field_id] = 0;
		field_data_buffer_len[field_id] = read_size;
		field_data_read_buffers[field_id].clear();
		field_data_read_buffers[field_id].resize(read_size);

		// 计算读取位置
		size_t read_pos = columnar_data_offset + ((field_id > 0) ? field_type_offset_list[field_id - 1] : 0) + field_data_now_pos[field_id];
		if (!reader->fread(field_data_read_buffers[field_id].data(), read_size, read_pos))
		{
			std::cerr << "read fail field data buffer" << std::endl;
			exit(-1);
		}
	}

	void DocumentSSTableParser::ReadSpecialPositionVariableLengthFieldDataBuffer(field_type_t field_id, size_t read_begin_pos)
	{
		// 变长字段的数据区长度同样直接用 field_data_len（数据区在 offset 表/掩码之前）。
		size_t read_size = std::min(options->READ_BUFFER_SIZE, (size_t)field_data_len[field_id] - read_begin_pos);

		field_data_now_pos[field_id] = read_begin_pos;
		field_data_buffer_len[field_id] = read_size;
		field_data_read_buffers[field_id].clear();
		field_data_read_buffers[field_id].resize(read_size);

		// 计算读取位置
		size_t read_pos = columnar_data_offset + ((field_id > 0) ? field_type_offset_list[field_id - 1] : 0) + field_data_now_pos[field_id];
		if (!reader->fread(field_data_read_buffers[field_id].data(), read_size, read_pos))
		{
			std::cerr << "read fail field data buffer" << std::endl;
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

		// 计算读取位置：field_offset_now_pos 以「条目」为单位，需乘以每条目字节数
		size_t read_pos = field_start_offset + field_offset_now_pos[field_id] * sizeof(sstable_offset_t);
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

		// 计算读取位置：field_offset_now_pos 以「条目」为单位，需乘以每条目字节数
		size_t read_pos = field_start_offset + field_offset_now_pos[field_id] * sizeof(sstable_offset_t);
		if (!reader->fread(field_offset_read_buffers[field_id].data(), read_size, read_pos))
		{
			std::cout << "read fail field offset buffer" << std::endl;
			exit(-1);
		}
	}
	
	// 二分查找doc_id在doc_msg_list中的位置，找到doc_id的对应的树结构的offset
	std::pair<doc_offset_t, doc_offset_t> DocumentSSTableParser::getDocOffset(doc_id_t doc_id, time_t* delete_ts)
	{
		if (delete_ts) *delete_ts = 0;
		size_t left = 0;
		size_t right = doc_count - 1;
		// 每条 doc 元数据为三元组 (doc_id, doc_offset, delete_ts)
		size_t single_entry_size = sizeof(doc_id_t) + sizeof(doc_offset_t) + sizeof(time_t);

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
				// 读取该 doc 的删除标记时间戳
				if (delete_ts) {
					time_t del = 0;
					if (reader->fread(&del, sizeof(time_t), offset + sizeof(doc_id_t) + sizeof(doc_offset_t))) {
						*delete_ts = del;
					}
				}
				if(mid == 0) 
				return {0, doc_id_offset_end};
				else {
					// 前一条三元组的 doc_offset 即为本 doc 的 begin
					doc_offset_t doc_id_offset_begin;
					size_t prev_offset_pos = offset - single_entry_size + sizeof(doc_id_t);
					if (!reader->fread(&doc_id_offset_begin, sizeof(doc_offset_t), prev_offset_pos)) {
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
		// bitmap 为紧凑（非 null）位图，右对齐、MSB 优先：有效位数 n = field_type_count[field_id]
		// 第 i 个非 null 值对应全局位索引 (zero_off + i)，块号 (zero_off+i)/64，块内位 63-((zero_off+i)%64)
		size_t n = field_type_count[field_id];
		if (n == 0) {
			return;
		}
		size_t zero_off = (64 - (n % 64)) % 64; // 右对齐时第 0 块的前导 0 填充量
		// Keep the positional reader as the semantic reference implementation.
		// A sequential fixed-width fast path was intentionally removed: its
		// cursor semantics differ for sparse/null column occurrences and can
		// silently change filter results. Layout and mask caches remain safe
		// optimizations because they only reuse decoded immutable metadata.
		const bool debug_ol_number = std::getenv("BLEND_DEBUG_Q01_STAGES") && field_id == 67;
		size_t debug_selected = 0, debug_equal7 = 0;
		const size_t word_count = std::min(bitmap.size(), (n + 63) / 64);
		for (size_t word = 0; word < word_count; ++word) {
			uint64_t selected = bitmap[word];
			if (word == 0) selected &= std::numeric_limits<uint64_t>::max() >> zero_off;
			while (selected != 0) {
				const size_t leading = __builtin_clzll(selected);
				const uint64_t bit = uint64_t{1} << (63 - leading);
				selected &= ~bit;
				const size_t pos = word * 64 + leading - zero_off;
				auto [success, value] = getSpecialPositionFieldValue<T>(field_id, pos, time);
				if (debug_ol_number) {
					++debug_selected;
					if constexpr (std::is_arithmetic_v<T>) {
						if (success && static_cast<int64_t>(value) == 7) ++debug_equal7;
					}
				}
				if (!success || !value_filter.is_filter(value)) bitmap[word] &= ~bit;
			}
		}
		if (debug_ol_number)
			std::cerr << "[q01-stage] ol_number parser n=" << n
				<< " include_null=" << field_type_include_null_count[field_id]
				<< " selected=" << debug_selected << " equal7=" << debug_equal7;
	}

	template<typename T>
	DocumentSSTableParser::BitmapAggregateResult
	DocumentSSTableParser::aggregate_columnar_bitmap(field_type_t field_id,
		const std::vector<uint64_t>& bitmap, time_t time)
	{
		BitmapAggregateResult out;
		size_t n = field_type_count[field_id];
		if (n == 0 || bitmap.empty()) return out;
		size_t zero_off = (64 - (n % 64)) % 64;
		const size_t word_count = std::min(bitmap.size(), (n + 63) / 64);
		for (size_t word = 0; word < word_count; ++word) {
			uint64_t selected = bitmap[word];
			if (word == 0) selected &= std::numeric_limits<uint64_t>::max() >> zero_off;
			while (selected != 0) {
				const size_t leading = __builtin_clzll(selected);
				selected &= ~(uint64_t{1} << (63 - leading));
				const size_t pos = word * 64 + leading - zero_off;
				auto [ok, value] = getSpecialPositionFieldValue<T>(field_id, pos, time);
				if (!ok) continue;
				++out.count;
				if constexpr (std::is_arithmetic_v<T>) out.sum += static_cast<double>(value);
			}
		}
		return out;
	}

	// 获得field_id属性的所有null掩码，掩码存放在bitmap中，不需要对bitmap进行初始化，因为函数内会重新resize
	void DocumentSSTableParser::get_all_null_mask_for_field_id_uncached(field_type_t field_id, std::vector<uint64_t>& bitmap) {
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
		null_mask_string.resize(read_size); // 必须先分配缓冲区，否则 fread 写入空 string 的 data() 会越界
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
			// The persisted null mask is already grouped on 64-bit boundaries.
			// When the occurrence count is a multiple of 64, r_off == 0 and
			// shifting by l_off == 64 is undefined (and on x86 effectively
			// repeats the previous word), which ORs adjacent mask words together.
			if (r_off == 0) {
				bitmap[i] = current;
			} else {
				bitmap[i] |= last_value << l_off;
				bitmap[i] |= current >> r_off;
			}
			last_value = current;
		}
	}

	// 获得field_id属性的对第k层的mask掩码(k从1开始，也就是最顶层doc层是1)，掩码存放在bitmap中，不需要对bitmap进行初始化，因为函数内会重新resize
	void DocumentSSTableParser::get_kth_mask_for_field_id_uncached(field_type_t field_id, std::vector<uint64_t>& bitmap, size_t k) {
		// 提前检查 count==0，避免下方 unsigned 算术下溢（k*0-1 会 wrap 为 SIZE_MAX）
		size_t count = (size_t)field_type_include_null_count[field_id];
		if (count == 0) {
			return;
		}
		bool is_variable_length_data = (document_schema->fields[field_id].type == FieldType::STRING) 
			|| (document_schema->fields[field_id].type == FieldType::ARRAY)
			|| (document_schema->fields[field_id].type == FieldType::BINARY);
		size_t mask_start_pos = ((k - 1) * count) / 64;
		size_t mask_end_pos = (k * count - 1) / 64;
		size_t read_pos = columnar_data_offset  // 列存数据的offset
			+ (field_id == 0 ? 0 : field_type_offset_list[field_id - 1]) // 字段0的列存数据+字段1的列存数据+...+字段field-1的列存数据
			+ field_data_len[field_id] + (is_variable_length_data ? (size_t)field_type_count[field_id] * sizeof(sstable_offset_t) : 0)
			// 叶子字段的 mask 段前有 null_mask 需跳过；非叶子(LCA)不再落盘 null_mask，不跳过。
			+ (document_schema->is_leaf[field_id]
				? (count + 63) / 64 * sizeof(uint64_t)
				: 0)
			// 定位到第 k 层掩码所在的起始字（连续比特流中第 k 层从全局位 (k-1)*count 开始，
			// 即第 mask_start_pos 个 uint64 字）。k=1 时 mask_start_pos=0（顶层 LCA 恰好正确）；
			// k>=2（嵌套非顶层组 LCA）若不跳过则会误读到 k=1 层数据，导致跨层查询结果错误。
			+ mask_start_pos * sizeof(uint64_t);
		size_t read_size = (mask_end_pos - mask_start_pos + 1) * sizeof(uint64_t);
		// 获取x到lca的mask掩码
		std::string mask_string;
		mask_string.resize(read_size); // 必须先分配缓冲区，否则 fread 写入空 string 的 data() 会越界
		if (!reader->fread(mask_string.data(), read_size, read_pos))
		{
			std::cout << "read fail field mask buffer" << std::endl;
			exit(-1);
		}
		// 掩码在文件中按"连续比特流"存储（writeMaskList）：第 k 层占据流内全局位区间
		// [S, S+count)（S=(k-1)*count），64 位/字、MSB 优先打包，跨层不做字节对齐、末尾统一补 0。
		// 逐个 occurrence 从流内全局位 gbit=S+i 直接取位并按 MSB 优先右对齐写入输出位图。
		// 注意：read_pos 必须已跳过 mask_start_pos 个字定位到第 k 层起始（见上），否则 k>=2
		// （嵌套非顶层组 LCA）会误读到第 1 层数据。
		size_t bitmap_len = (count + 63) / 64;
		bitmap.assign(bitmap_len, 0);
		// 右对齐填充量：block0 顶部 zero_off 位为 0 填充，随后 count 个有效位按 MSB 优先向低位排列。
		size_t zero_off = (64 - (count % 64)) % 64;
		size_t S = (k - 1) * count; // 本层在连续掩码流内的全局起始位
		for (size_t i = 0; i < count; i++) {
			size_t gbit = S + i;                            // 流内全局位序（MSB 优先）
			size_t local_word = gbit / 64 - mask_start_pos; // mask_string 内的字下标
			size_t src_pos = 63 - (gbit % 64);              // 字内 MSB 优先位位置
			uint64_t bit = (util::GetDecodeFixed<uint64_t>(
				mask_string.data() + local_word * sizeof(uint64_t)) >> src_pos) & 1ULL;
			if (bit) {
				size_t oidx = zero_off + i;                 // 输出位图内的全局位序
				bitmap[oidx / 64] |= (1ULL << (63 - (oidx % 64)));
			}
		}
	}

	void DocumentSSTableParser::get_to_root_mask_for_field_id_uncached(
		field_type_t field_id, std::vector<uint64_t>& bitmap)
	{
		bitmap.clear();
		// The document root is a logical LCA only; it has no columnar field
		// entry.  Represent one root occurrence per physical document so the
		// normal bitmap synchronisation code can still align (doc_id, root bit).
		if (field_id == std::numeric_limits<field_type_t>::max()) {
			const size_t n = static_cast<size_t>(doc_count);
			bitmap.assign((n + 63) / 64, 0);
			const size_t zero_off = (64 - (n % 64)) % 64;
			for (size_t i = 0; i < n; ++i) {
				const size_t bit = zero_off + i;
				bitmap[bit / 64] |= (uint64_t{1} << (63 - (bit % 64)));
			}
			return;
		}
		const size_t n = static_cast<size_t>(field_type_include_null_count[field_id]);
		if (n == 0) return;
		auto get_bit = [](const std::vector<uint64_t>& bm, size_t count, size_t pos) {
			const size_t index = (64 - (count % 64)) % 64 + pos;
			return index / 64 < bm.size() &&
				((bm[index / 64] >> (63 - (index % 64))) & 1ULL);
		};
		auto set_bit = [](std::vector<uint64_t>& bm, size_t count, size_t pos) {
			const size_t index = (64 - (count % 64)) % 64 + pos;
			bm[index / 64] |= (1ULL << (63 - (index % 64)));
		};

		if (!document_schema->is_leaf[field_id]) {
			get_kth_mask_for_field_id_uncached(field_id, bitmap, 1);
			return;
		}

		field_type_t top_group = static_cast<field_type_t>(-1);
		size_t current = field_id;
		while (current < document_schema->pre.size() &&
			document_schema->pre[current] != SIZE_MAX) {
			current = document_schema->pre[current];
			if (current < document_schema->is_leaf.size() &&
				!document_schema->is_leaf[current])
				top_group = static_cast<field_type_t>(current);
		}
		bitmap.assign((n + 63) / 64, 0);
		if (top_group == static_cast<field_type_t>(-1)) {
			// Root scalar fields have one occurrence per document.
			for (size_t i = 0; i < n; ++i) set_bit(bitmap, n, i);
			return;
		}

		std::vector<uint64_t> leaf_to_top;
		get_kth_mask_for_field_id_uncached(
			field_id, leaf_to_top, document_schema->high[top_group]);
		std::vector<uint64_t> top_to_root;
		get_kth_mask_for_field_id_uncached(top_group, top_to_root, 1);
		const size_t top_count = static_cast<size_t>(
			field_type_include_null_count[top_group]);
		size_t top_pos = 0;
		for (size_t leaf_pos = 0; leaf_pos < n; ++leaf_pos) {
			if (!get_bit(leaf_to_top, n, leaf_pos)) continue;
			if (top_pos < top_count && get_bit(top_to_root, top_count, top_pos))
				set_bit(bitmap, n, leaf_pos);
			++top_pos;
		}
		if (top_pos != top_count) {
			throw std::runtime_error(
				"field-to-root mask cardinality mismatch: field=" +
				std::to_string(field_id) + " top=" + std::to_string(top_group) +
				" leaf_runs=" + std::to_string(top_pos) +
				" top_nodes=" + std::to_string(top_count));
		}
	}

	// These masks are immutable SSTable layout data. Parser read buffers remain
	// transaction-local, while decoded vectors are published through the file
	// metadata index for reuse by later parser handles. Disk reads happen outside
	// query_index_mutex; only the short lookup/publication sections are locked.
	void DocumentSSTableParser::get_all_null_mask_for_field_id(
		field_type_t field_id, std::vector<uint64_t>& bitmap)
	{
		if (!metadata || field_id >= field_type_include_null_count.size()) {
			get_all_null_mask_for_field_id_uncached(field_id, bitmap);
			return;
		}
		{
			std::lock_guard<std::mutex> lock(metadata->query_index_mutex);
			if (!metadata->query_index)
				metadata->query_index = std::make_shared<SstableQueryIndex>();
			auto& slots = metadata->query_index->null_masks;
			if (slots.size() <= field_id) slots.resize(static_cast<size_t>(field_id) + 1);
			if (slots[field_id]) {
				bitmap = *slots[field_id];
				if (g_query_stage_profile) {
					g_query_stage_profile->add_counter("mask_cache_hits", 1);
					g_query_stage_profile->add_counter("null_mask_cache_hits", 1);
				}
				return;
			}
		}

		if (g_query_stage_profile)
			g_query_stage_profile->add_counter("mask_cache_misses", 1);
		std::vector<uint64_t> built;
		get_all_null_mask_for_field_id_uncached(field_id, built);
		if (g_query_stage_profile) {
			g_query_stage_profile->add_counter("mask_cache_builds", 1);
			g_query_stage_profile->add_counter(
				"mask_cache_bytes", static_cast<uint64_t>(built.size() * sizeof(uint64_t)));
		}
		auto candidate = std::make_shared<const std::vector<uint64_t>>(std::move(built));
		std::lock_guard<std::mutex> lock(metadata->query_index_mutex);
		if (!metadata->query_index)
			metadata->query_index = std::make_shared<SstableQueryIndex>();
		auto& slots = metadata->query_index->null_masks;
		if (slots.size() <= field_id) slots.resize(static_cast<size_t>(field_id) + 1);
		if (!slots[field_id]) slots[field_id] = candidate;
		bitmap = *slots[field_id];
	}

	void DocumentSSTableParser::get_kth_mask_for_field_id(
		field_type_t field_id, std::vector<uint64_t>& bitmap, size_t k)
	{
		if (!metadata || field_id >= field_type_include_null_count.size()) {
			get_kth_mask_for_field_id_uncached(field_id, bitmap, k);
			return;
		}
		{
			std::lock_guard<std::mutex> lock(metadata->query_index_mutex);
			if (!metadata->query_index)
				metadata->query_index = std::make_shared<SstableQueryIndex>();
			auto& fields = metadata->query_index->level_masks;
			if (fields.size() <= field_id) fields.resize(static_cast<size_t>(field_id) + 1);
			if (fields[field_id].size() <= k) fields[field_id].resize(k + 1);
			if (fields[field_id][k]) {
				bitmap = *fields[field_id][k];
				if (g_query_stage_profile) {
					g_query_stage_profile->add_counter("mask_cache_hits", 1);
					g_query_stage_profile->add_counter("level_mask_cache_hits", 1);
				}
				return;
			}
		}

		if (g_query_stage_profile)
			g_query_stage_profile->add_counter("mask_cache_misses", 1);
		std::vector<uint64_t> built;
		get_kth_mask_for_field_id_uncached(field_id, built, k);
		if (g_query_stage_profile) {
			g_query_stage_profile->add_counter("mask_cache_builds", 1);
			g_query_stage_profile->add_counter(
				"mask_cache_bytes", static_cast<uint64_t>(built.size() * sizeof(uint64_t)));
		}
		auto candidate = std::make_shared<const std::vector<uint64_t>>(std::move(built));
		std::lock_guard<std::mutex> lock(metadata->query_index_mutex);
		if (!metadata->query_index)
			metadata->query_index = std::make_shared<SstableQueryIndex>();
		auto& fields = metadata->query_index->level_masks;
		if (fields.size() <= field_id) fields.resize(static_cast<size_t>(field_id) + 1);
		if (fields[field_id].size() <= k) fields[field_id].resize(k + 1);
		if (!fields[field_id][k]) fields[field_id][k] = candidate;
		bitmap = *fields[field_id][k];
	}

	void DocumentSSTableParser::get_to_root_mask_for_field_id(
		field_type_t field_id, std::vector<uint64_t>& bitmap)
	{
		const bool root = field_id == std::numeric_limits<field_type_t>::max();
		if (!metadata || (!root && field_id >= field_type_include_null_count.size())) {
			get_to_root_mask_for_field_id_uncached(field_id, bitmap);
			return;
		}
		{
			std::lock_guard<std::mutex> lock(metadata->query_index_mutex);
			if (!metadata->query_index)
				metadata->query_index = std::make_shared<SstableQueryIndex>();
			if (root) {
				if (metadata->query_index->root_mask) {
					bitmap = *metadata->query_index->root_mask;
					if (g_query_stage_profile) {
						g_query_stage_profile->add_counter("mask_cache_hits", 1);
						g_query_stage_profile->add_counter("to_root_mask_cache_hits", 1);
					}
					return;
				}
			} else {
				auto& slots = metadata->query_index->to_root_masks;
				if (slots.size() <= field_id) slots.resize(static_cast<size_t>(field_id) + 1);
				if (slots[field_id]) {
					bitmap = *slots[field_id];
					if (g_query_stage_profile) {
						g_query_stage_profile->add_counter("mask_cache_hits", 1);
						g_query_stage_profile->add_counter("to_root_mask_cache_hits", 1);
					}
					return;
				}
			}
		}

		if (g_query_stage_profile)
			g_query_stage_profile->add_counter("mask_cache_misses", 1);
		std::vector<uint64_t> built;
		get_to_root_mask_for_field_id_uncached(field_id, built);
		if (g_query_stage_profile) {
			g_query_stage_profile->add_counter("mask_cache_builds", 1);
			g_query_stage_profile->add_counter(
				"mask_cache_bytes", static_cast<uint64_t>(built.size() * sizeof(uint64_t)));
		}
		auto candidate = std::make_shared<const std::vector<uint64_t>>(std::move(built));
		std::lock_guard<std::mutex> lock(metadata->query_index_mutex);
		if (!metadata->query_index)
			metadata->query_index = std::make_shared<SstableQueryIndex>();
		if (root) {
			if (!metadata->query_index->root_mask)
				metadata->query_index->root_mask = candidate;
			bitmap = *metadata->query_index->root_mask;
		} else {
			auto& slots = metadata->query_index->to_root_masks;
			if (slots.size() <= field_id) slots.resize(static_cast<size_t>(field_id) + 1);
			if (!slots[field_id]) slots[field_id] = candidate;
			bitmap = *slots[field_id];
		}
	}

	// 现在把x到y的过滤抽象成一个x先到lca的过滤，然后lca进行同步，然后再进行y到lca的过滤，这个函数是x到lca的过滤
	template<typename T>
	std::vector<uint64_t> DocumentSSTableParser::filter_columnar_data_by_bitmap_from_x_to_lca(field_type_t field_id_x, field_type_t field_id_lca, std::vector<uint64_t>& bitmap_x, ValueFilter<T>& value_filter, time_t time, bool apply_x_filter) {
			// 如果 field_id_x 在本 SSTable 不存在（partial version 场景），直接返回空 bitmap
			if (field_type_include_null_count[field_id_x] == 0) {
				return std::vector<uint64_t>();
			}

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
		if (apply_x_filter)
			filter_columnar_data_by_bitmap(field_id_x, bitmap_x, value_filter, time);
		// Expand compact X bits into the include-null occurrence domain.
		std::vector<uint64_t> null_x;
		get_all_null_mask_for_field_id(field_id_x, null_x);
		size_t nx_inc = field_type_include_null_count[field_id_x];
		std::vector<uint64_t> x_inc((nx_inc + 63) / 64, 0);
		size_t compact_i = 0;
		for (size_t i = 0; i < nx_inc; ++i) {
			size_t z = (64 - (nx_inc % 64)) % 64, g = z + i;
			bool nonnull = g / 64 < null_x.size() && ((null_x[g / 64] >> (63 - (g % 64))) & 1ULL);
			if (!nonnull) continue;
			size_t cz = (64 - (field_type_count[field_id_x] % 64)) % 64, cg = cz + compact_i;
			if (cg / 64 < bitmap_x.size() && ((bitmap_x[cg / 64] >> (63 - (cg % 64))) & 1ULL))
				x_inc[g / 64] |= (1ULL << (63 - (g % 64)));
			++compact_i;
		}
		// Logical document-root LCA: collapse selected X occurrences to one
		// bit per document.  This is used when X and Y belong to independent
		// top-level branches (for example c_state and o_carrier_id in Q03).
		if (field_id_lca == std::numeric_limits<field_type_t>::max()) {
			std::vector<uint64_t> root_mask;
			get_to_root_mask_for_field_id(field_id_x, root_mask);
			const size_t doc_n = static_cast<size_t>(doc_count);
			std::vector<size_t> boundaries{0};
			for (size_t i = 0; i < nx_inc; ++i) {
				const size_t z = (64 - (nx_inc % 64)) % 64;
				const size_t g = z + i;
				if (g / 64 < root_mask.size() &&
					((root_mask[g / 64] >> (63 - (g % 64))) & 1ULL))
					boundaries.push_back(i + 1);
			}
			if (boundaries.size() != doc_n + 1)
				throw std::runtime_error("X->root mask cardinality mismatch: x=" +
					std::to_string(field_id_x) + " boundaries=" +
					std::to_string(boundaries.size() - 1) + " docs=" +
					std::to_string(doc_n));
			std::vector<uint64_t> bitmap_root((doc_n + 63) / 64, 0);
			compact_i = 0;
			for (size_t i = 0; i < nx_inc; ++i) {
				const size_t z = (64 - (nx_inc % 64)) % 64;
				const size_t g = z + i;
				const bool nonnull = g / 64 < null_x.size() &&
					((null_x[g / 64] >> (63 - (g % 64))) & 1ULL);
				bool selected = false;
				if (nonnull) {
					const size_t cz = (64 - (field_type_count[field_id_x] % 64)) % 64;
					const size_t cg = cz + compact_i;
					selected = cg / 64 < bitmap_x.size() &&
						((bitmap_x[cg / 64] >> (63 - (cg % 64))) & 1ULL);
					++compact_i;
				}
				if (!selected) continue;
				const auto it = std::upper_bound(boundaries.begin(), boundaries.end(), i);
				if (it == boundaries.begin()) continue;
				const size_t doc = static_cast<size_t>(it - boundaries.begin() - 1);
				if (doc >= doc_n) continue;
				const size_t zdoc = (64 - (doc_n % 64)) % 64;
				const size_t gd = zdoc + doc;
				bitmap_root[gd / 64] |= (uint64_t{1} << (63 - (gd % 64)));
			}
			return bitmap_root;
		}
		// The persisted level mask has one bit at the last occurrence of each
		// LCA segment (writeMaskList rotates the first boundary to a trailing
		// sentinel). Reduce the current X occurrence into its LCA before advancing
		// past that run-end. Advancing first shifts variable-length child runs to
		// the previous parent and can collapse two selected parents into one.
		size_t lca_high = document_schema->high[field_id_lca];
		std::vector<uint64_t> mask;
		get_kth_mask_for_field_id(field_id_x, mask, lca_high);
		size_t lca_count = 0;
		for (size_t i = 0; i < nx_inc; ++i) {
			size_t z = (64 - (nx_inc % 64)) % 64, g = z + i;
			if (g / 64 < mask.size() && ((mask[g / 64] >> (63 - (g % 64))) & 1ULL)) ++lca_count;
		}
		const size_t expected_lca_count = field_type_include_null_count[field_id_lca];
		if (lca_count != expected_lca_count) {
			throw std::runtime_error(
				"X->LCA occurrence cardinality mismatch: schema-completed null "
				"occurrences are required (x=" + std::to_string(field_id_x) +
				", lca=" + std::to_string(field_id_lca) + ", derived=" +
				std::to_string(lca_count) + ", expected=" +
				std::to_string(expected_lca_count) + ")");
		}
		std::vector<uint64_t> bitmap_lca((lca_count + 63) / 64, 0);
		size_t group = 0;
		for (size_t i = 0; i < nx_inc; ++i) {
			size_t z = (64 - (nx_inc % 64)) % 64, g = z + i;
			bool boundary = g / 64 < mask.size() && ((mask[g / 64] >> (63 - (g % 64))) & 1ULL);
			if (group < lca_count && g / 64 < x_inc.size() &&
				((x_inc[g / 64] >> (63 - (g % 64))) & 1ULL)) {
				size_t oz = (64 - (lca_count % 64)) % 64, og = oz + group;
				bitmap_lca[og / 64] |= (1ULL << (63 - (og % 64)));
			}
			if (boundary) ++group;
		}
		return bitmap_lca;
	}

	// 现在把x到y的过滤抽象成一个x先到lca的过滤，然后lca进行同步，然后再进行y到lca的过滤，这个函数是lca到y的过滤
	std::vector<uint64_t> DocumentSSTableParser::filter_columnar_data_by_bitmap_from_lca_to_y(field_type_t field_id_lca, field_type_t field_id_y, std::vector<uint64_t>& bitmap_lca) {
			// 如果 field_id_y 在本 SSTable 不存在（partial version 场景），直接返回空 bitmap
			if (field_type_include_null_count[field_id_y] == 0) {
				return std::vector<uint64_t>();
			}
			// bitmap_lca_include_null，此时bitmap长度为lca属性中null掩码的长度(也和掩码长度一致)
			//        |
			//        | 经过y属性到包含lca的mask的bitmap
			//        |
			// bitmap_y_include_null，此时bitmap长度是y属性中null掩码的长度（包含null）



		// 读取y字段的对lca层的mask掩码
		if (field_id_lca == std::numeric_limits<field_type_t>::max()) {
			const size_t yn = static_cast<size_t>(field_type_include_null_count[field_id_y]);
			const size_t doc_n = static_cast<size_t>(doc_count);
			std::vector<uint64_t> root_mask;
			get_to_root_mask_for_field_id(field_id_y, root_mask);
			std::vector<size_t> boundaries{0};
			for (size_t i = 0; i < yn; ++i) {
				const size_t z = (64 - (yn % 64)) % 64;
				const size_t g = z + i;
				if (g / 64 < root_mask.size() &&
					((root_mask[g / 64] >> (63 - (g % 64))) & 1ULL))
					boundaries.push_back(i + 1);
			}
			if (boundaries.size() != doc_n + 1)
				throw std::runtime_error("root->Y mask cardinality mismatch");
			// GROUP/GROUPARRAY targets have no compact value column or null mask.
			// Their bitmap domain is the include-null occurrence stream itself;
			// project each occurrence whose containing document bit is selected.
			if (!document_schema->is_leaf[field_id_y]) {
				std::vector<uint64_t> out((yn + 63) / 64, 0);
				for (size_t i = 0; i < yn; ++i) {
					const auto it = std::upper_bound(boundaries.begin(), boundaries.end(), i);
					if (it == boundaries.begin()) continue;
					const size_t doc = static_cast<size_t>(it - boundaries.begin() - 1);
					const size_t root_zero = (64 - (doc_n % 64)) % 64;
					const size_t rg = root_zero + doc;
					const bool selected = doc < doc_n && rg / 64 < bitmap_lca.size() &&
						((bitmap_lca[rg / 64] >> (63 - (rg % 64))) & 1ULL);
					if (selected) {
						const size_t z = (64 - (yn % 64)) % 64;
						const size_t g = z + i;
						out[g / 64] |= (uint64_t{1} << (63 - (g % 64)));
					}
				}
				return out;
			}
			std::vector<uint64_t> null_y;
			get_all_null_mask_for_field_id(field_id_y, null_y);
			const size_t compact_n = static_cast<size_t>(field_type_count[field_id_y]);
			std::vector<uint64_t> out((compact_n + 63) / 64, 0);
			const size_t root_zero = (64 - (doc_n % 64)) % 64;
			size_t compact_i = 0;
			for (size_t i = 0; i < yn; ++i) {
				const size_t z = (64 - (yn % 64)) % 64;
				const size_t g = z + i;
				const bool nonnull = g / 64 < null_y.size() &&
					((null_y[g / 64] >> (63 - (g % 64))) & 1ULL);
				if (!nonnull) continue;
				const auto it = std::upper_bound(boundaries.begin(), boundaries.end(), i);
				const size_t doc = it == boundaries.begin()
					? doc_n : static_cast<size_t>(it - boundaries.begin() - 1);
				const size_t gd = root_zero + doc;
				const bool selected = doc < doc_n && gd / 64 < bitmap_lca.size() &&
					((bitmap_lca[gd / 64] >> (63 - (gd % 64))) & 1ULL);
					if (selected) {
						const size_t zc = (64 - (compact_n % 64)) % 64;
						const size_t gc = zc + compact_i;
						if (gc / 64 >= out.size())
							throw std::runtime_error("root->leaf compact cardinality mismatch");
						out[gc / 64] |= (uint64_t{1} << (63 - (gc % 64)));
				}
				++compact_i;
			}
			if (compact_i != compact_n)
				throw std::runtime_error("root->leaf null-mask cardinality mismatch");
			return out;
		}
		size_t lca_high = document_schema->high[field_id_lca];
		std::vector<uint64_t> bitmap_mask_low;
		get_kth_mask_for_field_id(field_id_y, bitmap_mask_low, lca_high);

		std::vector<uint64_t> bitmap_y_include_null;
		// bitmap_pdep 不会自行 resize dst，要求 dst 与 mask 等长，否则会越界写入破坏堆。
		bitmap_y_include_null.resize(bitmap_mask_low.size(), 0);
		// 一系列操作将bitmap_lca变为bitmap_y_include_null
		// 1. bitmap_lca与bitmap_mask_low进行PDEP操作得到res_low， 即 res_low = PDEP(bitmap_lca, bitmap_mask_low)
		util::bitmap_pdep(bitmap_lca, bitmap_mask_low, bitmap_y_include_null);
		// 2. 构造 mask_high 并 res_high = PDEP(bitmap_lca, mask_high)
		// mask_high = (mask_low - 1) | sentinel：
		//   - mask_low - 1：清掉全局最低 set 位（最后一个段的 run-end），使剩余的各段 run-end
		//     恰好落在下一个（更低索引）段的 top+1 边界上（段连续）；
		//   - sentinel：在最高有效位之上一位 bit(64-zero_off) 补一位，作为顶层段(seg0) 的 top+1 边界。
		//   之后 res_high - res_low 即对每个被选中的段做 (1<<(top+1)) - (1<<bottom) 的按段填充。
		if (bitmap_mask_low.empty()) return std::vector<uint64_t>();
		size_t index = bitmap_mask_low.size() - 1;
		// 将bitmap_mask_low从后往前找到第一个大于0的值然后减1，从而得到bitmap_mask_low - 1
		while (1) {
			if(bitmap_mask_low[index] > 0) {
				bitmap_mask_low[index]--;
				break;
			}
			index--;
		}
		// 补 sentinel（顶层段 top+1 边界），否则顶层段无法被正确填充。
		{
			size_t y_valid_bits = field_type_include_null_count[field_id_y];
			size_t zero_off_y = (64 - (y_valid_bits % 64)) % 64;
			if (zero_off_y > 0) {
				bitmap_mask_low[0] |= (1ULL << (64 - zero_off_y));
			} else {
				bitmap_mask_low[0] |= (1ULL << 63);
			}
		}
		// 把bitmap_mask_low复用为res_high
		util::bitmap_pdep(bitmap_lca, bitmap_mask_low, bitmap_mask_low);
		// 3. bitmap_y_include_null = res_high - res_low
		//    bitmap_sub(src, dst, res) 计算 res = dst - src；此处 dst=res_high(bitmap_mask_low)，src=res_low(bitmap_y_include_null)。
		util::bitmap_sub(bitmap_y_include_null, bitmap_mask_low, bitmap_y_include_null);

		// final: 将bitmap_y_include_null与bitmap_y_null_mask做PEXT操作得到bitmap_y
		std::vector<uint64_t> bitmap_y, bitmap_y_null_mask;
		get_all_null_mask_for_field_id(field_id_y, bitmap_y_null_mask);
		util::bitmap_pext(bitmap_y_include_null, bitmap_y_null_mask, bitmap_y);

		return std::move(bitmap_y);
	}

	// 获取指定doc_id的文档条目（从SSTable重建单层完整DocumentEntry）
	// 实现思路：
	//   1. getDocOffset 定位该 doc 的三元组区间
	//   2. 读取三元组 [dfs(子节点数), field_id, second]
	//   3. 用栈按前序 + 子节点数重建 pre / json_tree / json_field_pool
	//      - 根节点(i=0)：field_id=65535, begin=0, end=0, pre=(uint16_t)-1
	//      - 非叶子(dfs>0)：begin=(uint16_t)second(pk), end=0
	//      - 叶子(dfs==0)：按 schema 类型解码列存值写入 content, 设 begin/end
	//   4. content 仅拼接纯值文本(< 65535 安全)
	std::shared_ptr<DocumentEntry> DocumentSSTableParser::getDocumentEntry(doc_id_t doc_id)
	{
		time_t del_ts = 0;
		auto [off_b, off_e] = getDocOffset(doc_id, &del_ts);
		if (off_b == std::numeric_limits<doc_offset_t>::max() &&
			off_e == std::numeric_limits<doc_offset_t>::max()) {
			// doc 不存在于本文件
			return nullptr;
		}

		// doc 级墓碑：命中且带删除标记，返回一个标记为 deleted 的空 entry，
		// 由上层（点查）识别为"已删除"，停止继续向更旧的文件查找。
		if (del_ts != 0) {
			auto tomb = std::make_shared<DocumentEntry>();
			tomb->doc_id = doc_id;
			tomb->timestamp = del_ts;
			tomb->deleted = true;
			tomb->prev_version = NONEINDEX;
			return tomb;
		}

		static constexpr size_t TRIPLE_SIZE =
			sizeof(tree_structure_t) + sizeof(field_type_t) + sizeof(field_value_pos_in_columnar_data_t);

		size_t triple_count = off_e - off_b;
		if (triple_count == 0) {
			return nullptr;
		}

		std::string raw_data;
		raw_data.resize(triple_count * TRIPLE_SIZE);
		// tree_structure 始终从文件偏移 0 开始
		if (!reader->fread(raw_data.data(), raw_data.size(), off_b * TRIPLE_SIZE)) {
			return nullptr;
		}

		// 解析三元组
		std::vector<tree_structure_t> dfs_list(triple_count);
		std::vector<field_type_t> field_id_list(triple_count);
		std::vector<field_value_pos_in_columnar_data_t> second_list(triple_count);
		{
			size_t pos = 0;
			for (size_t i = 0; i < triple_count; ++i) {
				dfs_list[i] = util::GetDecodeFixed<tree_structure_t>(raw_data.data() + pos);
				pos += sizeof(tree_structure_t);
				field_id_list[i] = util::GetDecodeFixed<field_type_t>(raw_data.data() + pos);
				pos += sizeof(field_type_t);
				second_list[i] = util::GetDecodeFixed<field_value_pos_in_columnar_data_t>(raw_data.data() + pos);
				pos += sizeof(field_value_pos_in_columnar_data_t);
			}
		}

		auto document_entry = std::make_shared<DocumentEntry>();
		document_entry->doc_id = doc_id;
		document_entry->timestamp = 0;
		document_entry->deleted = false;
		document_entry->prev_version = NONEINDEX;
		document_entry->json_tree.assign(triple_count, {});
		document_entry->pre.assign(triple_count, 0);
		document_entry->json_field_pool.resize(triple_count);
		document_entry->positions_by_field_id.assign(document_schema->fields.size(), {});

		std::string& content = document_entry->content;

		// 根节点
		{
			TreePointEntry& root = document_entry->json_field_pool[0];
			root.field_type_index = field_id_list[0];   // 通常为 65535
			root.begin = 0;
			root.end = 0;
			document_entry->pre[0] = static_cast<uint16_t>(-1);
			if (field_id_list[0] < document_schema->fields.size()) {
				document_entry->positions_by_field_id[field_id_list[0]].push_back(0);
			}
		}

		// 栈：pair(father_pool_index, remaining_children_count)
		std::stack<std::pair<size_t, tree_structure_t>> tree_stack;
		tree_stack.push(std::make_pair(static_cast<size_t>(0), dfs_list[0]));

		for (size_t i = 1; i < triple_count; ++i) {
			TreePointEntry& node = document_entry->json_field_pool[i];
			field_type_t field_id = field_id_list[i];
			node.field_type_index = field_id;

			if (dfs_list[i] == 0) {
				// 叶子节点：解码列存值写入 content
				FieldType field_type = (field_id < document_schema->fields.size())
					? document_schema->fields[field_id].type
					: FieldType::STRING;
				field_value_pos_in_columnar_data_t pos = second_list[i];
				node.begin = static_cast<uint32_t>(content.size());

				bool ok = false;
				switch (field_type) {
					case FieldType::STRING:
					case FieldType::ARRAY:
					case FieldType::BINARY: {
						auto [s, v] = getSpecialPositionFieldValue<std::string>(field_id, pos, MAXTIME);
						if (s) { content.append(v); ok = true; }
						break;
					}
					case FieldType::INT64:
					case FieldType::TIMESTAMP: {
						auto [s, v] = getSpecialPositionFieldValue<int64_t>(field_id, pos, MAXTIME);
						if (s) { content.append(std::to_string(v)); ok = true; }
						break;
					}
					case FieldType::INT32: {
						auto [s, v] = getSpecialPositionFieldValue<int32_t>(field_id, pos, MAXTIME);
						if (s) { content.append(std::to_string(v)); ok = true; }
						break;
					}
					case FieldType::DOUBLE: {
						auto [s, v] = getSpecialPositionFieldValue<double>(field_id, pos, MAXTIME);
						if (s) {
							char buf[64];
							int n = std::snprintf(buf, sizeof(buf), "%.17g", v);
							if (n > 0) content.append(buf, static_cast<size_t>(n));
							ok = true;
						}
						break;
					}
					case FieldType::BOOL: {
						auto [s, v] = getSpecialPositionFieldValue<bool>(field_id, pos, MAXTIME);
						if (s) { content.append(v ? "true" : "false"); ok = true; }
						break;
					}
					case FieldType::UINT8:
					case FieldType::GROUP: {
						auto [s, v] = getSpecialPositionFieldValue<uint8_t>(field_id, pos, MAXTIME);
						if (s) { content.append(std::to_string(static_cast<int>(v))); ok = true; }
						break;
					}
					default:
						break;
				}
				// Preserve null/unreadable leaves explicitly.  Using begin==end here
				// turns an optional value (notably ol_delivery_d for new orders)
				// into an empty-string leaf during reconstruction, which changes the
				// document multiset and makes disk reads disagree with the source.
				if (!ok) {
					node.begin = 0;
					node.end = NULL_LEAF_END;
				} else {
					node.end = static_cast<uint32_t>(content.size());
				}
			} else {
				// 非叶子节点（GROUPARRAY 元素）：begin=pk(uint32), end=0
				node.begin = static_cast<uint32_t>(second_list[i]);
				node.end = 0;
			}

			// 维护树结构
			size_t father = tree_stack.top().first;
			document_entry->json_tree[father].push_back(static_cast<uint16_t>(i));
			document_entry->pre[i] = static_cast<uint16_t>(father);
			if (field_id < document_schema->fields.size()) {
				document_entry->positions_by_field_id[field_id].push_back(i);
			}

			tree_structure_t remaining = tree_stack.top().second;
			tree_stack.pop();
			if (remaining > 1) {
				tree_stack.push(std::make_pair(father, static_cast<tree_structure_t>(remaining - 1)));
			}
			if (dfs_list[i] != 0) {
				tree_stack.push(std::make_pair(i, dfs_list[i]));
			}
		}

		return document_entry;
	}

	// 显式实例化模板函数
	template std::pair<bool, bool> DocumentSSTableParser::getNextFieldValue<bool>(field_type_t, time_t);
	template std::pair<bool, uint8_t> DocumentSSTableParser::getNextFieldValue<uint8_t>(field_type_t, time_t);
	template std::pair<bool, int32_t> DocumentSSTableParser::getNextFieldValue<int32_t>(field_type_t, time_t);
	template std::pair<bool, int64_t> DocumentSSTableParser::getNextFieldValue<int64_t>(field_type_t, time_t);
	template std::pair<bool, double> DocumentSSTableParser::getNextFieldValue<double>(field_type_t, time_t);
	template std::pair<bool, std::string> DocumentSSTableParser::getNextFieldValue<std::string>(field_type_t, time_t);

	template std::pair<bool, uint8_t> DocumentSSTableParser::getSpecialPositionFieldValue<uint8_t>(field_type_t, field_value_pos_in_columnar_data_t, time_t);
	template std::pair<bool, int32_t> DocumentSSTableParser::getSpecialPositionFieldValue<int32_t>(field_type_t, field_value_pos_in_columnar_data_t, time_t);
	template std::pair<bool, int64_t> DocumentSSTableParser::getSpecialPositionFieldValue<int64_t>(field_type_t, field_value_pos_in_columnar_data_t, time_t);
	template std::pair<bool, double> DocumentSSTableParser::getSpecialPositionFieldValue<double>(field_type_t, field_value_pos_in_columnar_data_t, time_t);
	template std::pair<bool, bool> DocumentSSTableParser::getSpecialPositionFieldValue<bool>(field_type_t, field_value_pos_in_columnar_data_t, time_t);
	template std::pair<bool, std::string> DocumentSSTableParser::getSpecialPositionFieldValue<std::string>(field_type_t, field_value_pos_in_columnar_data_t, time_t);

	// filter_columnar_data_by_bitmap<T>
	template void DocumentSSTableParser::filter_columnar_data_by_bitmap<uint8_t>(field_type_t, std::vector<uint64_t>&, ValueFilter<uint8_t>&, time_t);
	template void DocumentSSTableParser::filter_columnar_data_by_bitmap<int32_t>(field_type_t, std::vector<uint64_t>&, ValueFilter<int32_t>&, time_t);
	template void DocumentSSTableParser::filter_columnar_data_by_bitmap<int64_t>(field_type_t, std::vector<uint64_t>&, ValueFilter<int64_t>&, time_t);
	template void DocumentSSTableParser::filter_columnar_data_by_bitmap<double>(field_type_t, std::vector<uint64_t>&, ValueFilter<double>&, time_t);
	template void DocumentSSTableParser::filter_columnar_data_by_bitmap<std::string>(field_type_t, std::vector<uint64_t>&, ValueFilter<std::string>&, time_t);
	template DocumentSSTableParser::BitmapAggregateResult DocumentSSTableParser::aggregate_columnar_bitmap<uint8_t>(field_type_t, const std::vector<uint64_t>&, time_t);
	template DocumentSSTableParser::BitmapAggregateResult DocumentSSTableParser::aggregate_columnar_bitmap<int32_t>(field_type_t, const std::vector<uint64_t>&, time_t);
	template DocumentSSTableParser::BitmapAggregateResult DocumentSSTableParser::aggregate_columnar_bitmap<int64_t>(field_type_t, const std::vector<uint64_t>&, time_t);
	template DocumentSSTableParser::BitmapAggregateResult DocumentSSTableParser::aggregate_columnar_bitmap<double>(field_type_t, const std::vector<uint64_t>&, time_t);
	template DocumentSSTableParser::BitmapAggregateResult DocumentSSTableParser::aggregate_columnar_bitmap<std::string>(field_type_t, const std::vector<uint64_t>&, time_t);

	// filter_columnar_data_by_bitmap_from_x_to_lca<T>
	template std::vector<uint64_t> DocumentSSTableParser::filter_columnar_data_by_bitmap_from_x_to_lca<uint8_t>(field_type_t, field_type_t, std::vector<uint64_t>&, ValueFilter<uint8_t>&, time_t, bool);
	template std::vector<uint64_t> DocumentSSTableParser::filter_columnar_data_by_bitmap_from_x_to_lca<int32_t>(field_type_t, field_type_t, std::vector<uint64_t>&, ValueFilter<int32_t>&, time_t, bool);
	template std::vector<uint64_t> DocumentSSTableParser::filter_columnar_data_by_bitmap_from_x_to_lca<int64_t>(field_type_t, field_type_t, std::vector<uint64_t>&, ValueFilter<int64_t>&, time_t, bool);
	template std::vector<uint64_t> DocumentSSTableParser::filter_columnar_data_by_bitmap_from_x_to_lca<double>(field_type_t, field_type_t, std::vector<uint64_t>&, ValueFilter<double>&, time_t, bool);
	template std::vector<uint64_t> DocumentSSTableParser::filter_columnar_data_by_bitmap_from_x_to_lca<std::string>(field_type_t, field_type_t, std::vector<uint64_t>&, ValueFilter<std::string>&, time_t, bool);
}
