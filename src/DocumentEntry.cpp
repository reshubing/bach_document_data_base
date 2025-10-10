#include "BACH/memory/DocumentEntry.h"
#include "BACH/memory/DocumentCollectionManager.h"
#include <algorithm>
#include <cctype>

namespace BACH
{
	// 解析JSON并构建树结构，返回主键值
	PrimaryKeyValue DocumentEntry::parse_doc_value(const std::string& json_str, const CollectionSchema* schema) {
		if (!schema) {
			throw std::runtime_error("Schema not set");
		}

		// 清空之前的树结构
		json_tree.clear();
		json_field_pool.clear();

		std::vector<std::string> pk_values;
		size_t pos = 1; // 跳过{

		// 设置content为整个JSON字符串
		content = json_str;

		// 开始解析根对象
		size_t root_pos = 0;
        json_field_pool.empalce_bach();
		parse_json_object(json_str, pos, root_pos, schema, pk_values, "");

		// 构造PrimaryKeyValue
		PrimaryKeyValue pk;
		if (pk_values.size() == 1) {
			pk = pk_values[0];
		} else {
			for (size_t i = 0; i < pk_values.size(); ++i) {
				if (i > 0) pk += "|";
				pk += pk_values[i];
			}
		}

		return pk;
	}

	// 递归解析JSON对象
	void DocumentEntry::parse_json_object(const std::string& json_str, size_t& pos, size_t father_pos,
										  const CollectionSchema* schema, std::vector<std::string>& pk_values,
										  const std::string& prefix) {
		json_tree.emplace_back();

		while (pos < json_str.length()) {
			// 跳过空白
			while (pos < json_str.length() && std::isspace(json_str[pos])) pos++;
			if (pos >= json_str.length() || json_str[pos] == '}') break;

			// 解析字段名
			if (json_str[pos] != '"') throw std::runtime_error("Invalid JSON");
			pos++; // 跳过"
			size_t field_name_start = pos;
			while (pos < json_str.length() && json_str[pos] != '"') pos++;
			std::string field_name = json_str.substr(field_name_start, pos - field_name_start);
			pos++; // 跳过"

			// 跳过:和空白
			while (pos < json_str.length() && (std::isspace(json_str[pos]) || json_str[pos] == ':')) pos++;

			// 解析值
			size_t value_start = pos;
			size_t value_end = pos;

			// 构建完整的字段路径
			std::string full_field_name = field_name;
			if (!prefix.empty()) {
				full_field_name = prefix + "." + field_name;
			}

			// 获取字段索引和类型
			auto it = schema->field_index.find(full_field_name);
			uint8_t field_type = static_cast<uint8_t>(FieldType::STRING); // 默认类型
			if (it != schema->field_index.end()) {
				size_t index = it->second;
				field_type = static_cast<uint8_t>(schema->fields[index].type);
			}

			if (json_str[pos] == '{') {
				// 对象类型
				pos++; // 跳过{
                size_t current_field_pos_in_pool = json_field_pool.size();
                //json_field_pool.emplace_back(TreePointEntry{field_type, static_cast<uint16_t>(value_start), static_cast<uint16_t>(0)});
                json_field_pool.emplace_back(TreePointEntry{field_type, static_cast<uint16_t>(0), static_cast<uint16_t>(0)});
				parse_json_object(json_str, pos, current_field_pos_in_pool, schema, pk_values, full_field_name);
				if (pos >= json_str.length() || json_str[pos] != '}') throw std::runtime_error("Invalid JSON");
				pos++; // 跳过}

                //json_field_pool[current_field_pos_in_pool].end = pos;

				// 添加到父节点的子节点列表
				json_tree[father_pos].push_back(static_cast<uint8_t>(current_field_pos_in_pool));

			} else if (json_str[pos] == '[') {
				// 数组类型 - 处理数组中的对象
				pos++; // 跳过[

				// 遍历数组中的元素
				while (pos < json_str.length() && json_str[pos] != ']') {
					// 跳过空白和逗号
					while (pos < json_str.length() && (std::isspace(json_str[pos]) || json_str[pos] == ',')) pos++;
					if (pos >= json_str.length() || json_str[pos] == ']') break;

					if (json_str[pos] == '{') {
						// 数组元素是对象，递归解析
						size_t element_start = pos;
						pos++; // 跳过{
                        size_t current_field_pos_in_pool = json_field_pool.size();
                        json_field_pool.emplace_back(TreePointEntry{field_type, static_cast<uint16_t>(0), static_cast<uint16_t>(0)}); 
						parse_json_object(json_str, pos, current_field_pos_in_pool, schema, pk_values, full_field_name);
						if (pos >= json_str.length() || json_str[pos] != '}') throw std::runtime_error("Invalid JSON");
						pos++; // 跳过}

						// 添加到父节点的子节点列表
						json_tree[father_pos].push_back(static_cast<uint8_t>(current_field_pos_in_pool));
					} else {
						// 其他类型的数组元素，说明是数组
						while (pos < json_str.length() && json_str[pos] != ']') pos++;
                        size_t current_field_pos_in_pool = json_field_pool.size();
                        value_end = pos;
                        json_field_pool.emplace_back(TreePointEntry{field_type, static_cast<uint16_t>(value_start), static_cast<uint16_t>(value_end)}); 
                        json_tree[father_pos].push_back(static_cast<uint8_t>(current_field_pos_in_pool)); 
					}
				}

				if (pos >= json_str.length() || json_str[pos] != ']') throw std::runtime_error("Invalid JSON");
				pos++; // 跳过]
				value_end = pos;

			} else if (json_str[pos] == '"') {
				// 字符串类型
				pos++;
				while (pos < json_str.length() && json_str[pos] != '"') {
					if (json_str[pos] == '\\') pos++;
					pos++;
				}
				value_end = pos + 1;
				pos++; // 跳过"

				// 创建TreePointEntry
				size_t current_field_pos_in_pool = json_field_pool.size();
				json_field_pool.emplace_back(TreePointEntry{field_type, static_cast<uint16_t>(value_start), static_cast<uint16_t>(value_end)});

				// 添加到父节点的子节点列表
				json_tree[father_pos].push_back(static_cast<uint8_t>(current_field_pos_in_pool));

			} else if (json_str.substr(pos, 4) == "null") {
				// null类型
				value_end = pos + 4;
				pos += 4;

				// 创建TreePointEntry
				size_t current_field_pos_in_pool = json_field_pool.size();
				json_field_pool.emplace_back(TreePointEntry{static_cast<uint8_t>(FieldType::NIL), static_cast<uint16_t>(value_start), static_cast<uint16_t>(value_end)});

				// 添加到父节点的子节点列表
				json_tree[father_pos].push_back(static_cast<uint8_t>(current_field_pos_in_pool));

			} else if (json_str.substr(pos, 4) == "true" || json_str.substr(pos, 5) == "false") {
				// 布尔类型
				if (json_str.substr(pos, 4) == "true") {
					value_end = pos + 4;
					pos += 4;
				} else {
					value_end = pos + 5;
					pos += 5;
				}

				// 创建TreePointEntry
				size_t current_field_pos_in_pool = json_field_pool.size();
				json_field_pool.emplace_back(TreePointEntry{static_cast<uint8_t>(FieldType::BOOL), static_cast<uint16_t>(value_start), static_cast<uint16_t>(value_end)});

				// 添加到父节点的子节点列表
				json_tree[father_pos].push_back(static_cast<uint8_t>(current_field_pos_in_pool));

			} else {
				// 数字类型或其他
				while (pos < json_str.length() && json_str[pos] != ',' && json_str[pos] != '}') pos++;
				value_end = pos;

				// 根据字段类型设置
				if (field_type == static_cast<uint8_t>(FieldType::INT64) ||
					field_type == static_cast<uint8_t>(FieldType::DOUBLE)) {
					// 数字类型保持原有field_type
				} else {
					field_type = static_cast<uint8_t>(FieldType::STRING); // 默认当作字符串
				}

				// 创建TreePointEntry
				size_t current_field_pos_in_pool = json_field_pool.size();
				json_field_pool.emplace_back(TreePointEntry{field_type, static_cast<uint16_t>(value_start), static_cast<uint16_t>(value_end)});

				// 添加到父节点的子节点列表
				json_tree[father_pos].push_back(static_cast<uint8_t>(current_field_pos_in_pool));
			}

			// 检查是否为主键字段（只在根级别检查）
			if (prefix.empty() && std::find(schema->primary_key_fields.begin(), schema->primary_key_fields.end(), field_name) != schema->primary_key_fields.end()) {
				std::string value_str = json_str.substr(value_start, value_end - value_start);
				pk_values.push_back(value_str);
			}

            // 跳过空白
			while (pos < json_str.length() && std::isspace(json_str[pos])) pos++;
			// 跳过,
			if (pos < json_str.length() && json_str[pos] == ',') pos++;
		}
	}
}
