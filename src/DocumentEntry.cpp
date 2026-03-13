#include "BACH/memory/DocumentEntry.h"
#include "BACH/memory/DocumentCollectionManager.h"
#include <algorithm>
#include <cctype>

namespace BACH
{
	// 解析JSON并构建树结构，返回主键值（优化版本）
	PrimaryKeyValue DocumentEntry::parse_doc_value(const std::string& json_str, const CollectionSchema* schema) {
		if (!schema) {
			throw std::runtime_error("Schema not set");
		}

		// 清空之前的树结构
		json_tree.clear();
		pre.clear();
		json_field_pool.clear();
		positions_by_field_id.clear();

		std::vector<std::string> pk_values;

		// 设置content为整个JSON字符串
		content = json_str;

		// 【优化1】预分配内存，减少重新分配
		size_t estimated_fields = schema->fields.size() + 100; // 预估字段数量
		json_tree.reserve(estimated_fields);
		pre.reserve(estimated_fields);
		json_field_pool.reserve(estimated_fields);
		positions_by_field_id.resize(schema->fields.size());
		for (auto& vec : positions_by_field_id) {
			vec.reserve(16); // 每个字段预估有16个位置
		}

		// 【优化2】构建主键字段ID集合，避免每次字符串比较
		std::unordered_set<uint16_t> primary_key_ids;
		for (const auto& pk_name : schema->primary_key_fields) {
			auto it = schema->field_index.find(pk_name);
			if (it != schema->field_index.end()) {
				primary_key_ids.insert(static_cast<uint16_t>(it->second));
			}
		}

		size_t pos = 0;
		// 跳过前导空白字符
		while (pos < json_str.length() && static_cast<unsigned char>(json_str[pos]) <= 32) pos++;
		if (pos >= json_str.length() || json_str[pos] != '{') {
			throw std::runtime_error("Invalid JSON: expected '{' at start");
		}
		pos++; // 跳过{

		// 开始解析根对象
		size_t root_pos = 0;
        json_field_pool.emplace_back(TreePointEntry{static_cast<uint16_t>(-1), static_cast<uint16_t>(0), static_cast<uint16_t>(0)});
		pre.push_back((uint16_t)-1);
		parse_json_object_optimized(json_str, pos, root_pos, schema, pk_values, primary_key_ids, "");

		// 构造PrimaryKeyValue
		PrimaryKeyValue pk;
		if (pk_values.size() == 1) {
			pk = std::move(pk_values[0]);
		} else {
			pk.reserve(pk_values.size() * 10); // 预分配
			for (size_t i = 0; i < pk_values.size(); ++i) {
				if (i > 0) pk += "|";
				pk += pk_values[i];
			}
		}

		return pk;
	}

	// 对json_tree进行排序，按照field_type_index排序
	void DocumentEntry::sort_json_tree() {
		// 倒着遍历json_tree
		for (auto it = json_tree.rbegin(); it != json_tree.rend(); ++it) {
			auto& subtree = *it;
			std::sort(subtree.begin(), subtree.end(),
				[this](uint16_t a, uint16_t b) {
					// 首先比较field_type_index
					if (json_field_pool[a].field_type_index != json_field_pool[b].field_type_index) {
						return json_field_pool[a].field_type_index < json_field_pool[b].field_type_index;
					}

					// 如果field_type_index相等，递归比较子树
					return compare_subtrees(a, b);
				});
		}
	}

	// merge两个DocumentEntry的时候，只有json_tree、json_field_pool和content需要合并重构，其余的doc_id等属性还是this的值
	std::shared_ptr<DocumentEntry> DocumentEntry::merger_entry(std::shared_ptr<DocumentEntry> other_entry) {
		std::shared_ptr<DocumentEntry> new_entry = std::make_shared<DocumentEntry>();
		new_entry->doc_id = this->doc_id;
		new_entry->timestamp = this->timestamp;
		new_entry->deleted = this->deleted;
		new_entry->prev_version = this->prev_version;

		// 重构json_tree、json_field_pool和content，本质上就是合并两个树
		size_t this_index = 0, other_index = 0;
		vector<vector<uint16_t>> new_json_tree;
		vector<TreePointEntry> new_json_field_pool;
		std::string new_content;
		while (this_index < this->json_field_pool.size() || other_index < other_entry->json_field_pool.size()) {
			if (this->json_field_pool[this_index].field_type_index != other_entry->json_field_pool[other_index].field_type_index) {

			}
		}
		return new_entry;
	}
	// 将树的子树部分直接复制到新的树中
	// TODO: This function needs to be properly implemented
	/*
	void copy_tree_to_new_entry(
		vector<vector<uint16_t>>& new_json_tree, vector<TreePointEntry>& new_json_field_pool, std::string& new_content,
		vector<vector<uint16_t>>& old_json_tree, vector<TreePointEntry>& old_json_field_pool, std::string& old_content,
		size_t old_index) {
		TreePointEntry new_tree_point_entry = old_json_field_pool[old_index];
		new_tree_point_entry.begin = new_content.size();
		new_content.append(old_content.substr(old_json_field_pool[old_index].begin, old_json_field_pool[old_index].end - old_json_field_pool[old_index].begin));
		new_tree_point_entry.end = new_content.size();
		new_json_field_pool.push_back(new_tree_point_entry);
		new_json_tree.push_back(vector<uint16_t>());

		if(old_json_tree[old_index].size() == 0) {
			return;
		}
		for (size_t i = 0; i < old_json_tree[old_index].size(); i++) {
			copy_tree_to_new_entry(new_json_tree, new_json_field_pool, new_content, old_json_tree, old_json_field_pool, old_content, old_json_tree[old_index][i]);
		}
	}
	*/



	// 比较两个子树的辅助函数
	bool DocumentEntry::compare_subtrees(uint16_t a, uint16_t b) const {
		const auto& subtree_a = json_tree[a];
		const auto& subtree_b = json_tree[b];

		size_t min_size = std::min(subtree_a.size(), subtree_b.size());
		for (size_t i = 0; i < min_size; ++i) {
			uint16_t child_a = subtree_a[i];
			uint16_t child_b = subtree_b[i];

			// 比较子元素的field_type_index
			if (json_field_pool[child_a].field_type_index != json_field_pool[child_b].field_type_index) {
				return json_field_pool[child_a].field_type_index < json_field_pool[child_b].field_type_index;
			}

			// 如果field_type_index也相等，比较值
			const auto& field_a = json_field_pool[child_a];
			const auto& field_b = json_field_pool[child_b];

			if (field_a.begin < content.size() && field_a.end <= content.size() &&
				field_b.begin < content.size() && field_b.end <= content.size()) {
				std::string value_a = content.substr(field_a.begin, field_a.end - field_a.begin);
				std::string value_b = content.substr(field_b.begin, field_b.end - field_b.begin);

				if (value_a != value_b) {
					return value_a < value_b;
				}
			}
		}

		// 如果前面都相等，长度短的排在前面
		return subtree_a.size() < subtree_b.size();
	}

	// 递归解析JSON对象
	void DocumentEntry::parse_json_object(const std::string& json_str, size_t& pos, size_t father_pos,
										  const CollectionSchema* schema, std::vector<std::string>& pk_values,
										  const std::string& prefix, size_t* pk_begin_pos_in_nested_object, size_t* pk_end_pos_in_nested_object) {
		// 确保json_tree有足够的索引空间
		while (json_tree.size() <= father_pos) {
			json_tree.emplace_back();
		}
		pre.push_back(father_pos);

		while (pos < json_str.length()) {
			// 跳过空白
			while (pos < json_str.length() && std::isspace(json_str[pos])) pos++;
			if (pos >= json_str.length()) break;
			if (json_str[pos] == '}') {
				pos++; // 跳过}
				break;
			}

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
			auto field_it = schema->field_index.find(full_field_name);
			if (field_it == schema->field_index.end()) {
				throw std::runtime_error("Field '" + full_field_name + "' not found in schema");
			}
			uint16_t field_index = static_cast<uint16_t>(field_it->second);
			FieldType field_type = static_cast<FieldType>(schema->fields[field_it->second].type);


			// 根据字段类型处理
			if (field_type == FieldType::GROUP) {
				// 对象类型
				if (json_str[pos] != '{') {
					throw std::runtime_error("Expected '{' for GROUP field, but found '" + std::string(1, json_str[pos]) + "'");
				}
				pos++; // 跳过{
                size_t current_field_pos_in_pool = json_field_pool.size();
                json_field_pool.emplace_back(TreePointEntry{field_index, static_cast<uint16_t>(value_start), static_cast<uint16_t>(0)});
				positions_by_field_id[field_index].push_back(json_field_pool.size() - 1);
				parse_json_object(json_str, pos, current_field_pos_in_pool, schema, pk_values, full_field_name);

				json_field_pool[current_field_pos_in_pool].end = pos;	
				// 添加到父节点的子节点列表
				json_tree[father_pos].push_back(static_cast<uint16_t>(current_field_pos_in_pool));

			} else if (field_type == FieldType::GROUPARRAY) {
				// 数组类型
				if (json_str[pos] != '[') {
					throw std::runtime_error("Expected '[' for ARRAY field, but found '" + std::string(1, json_str[pos]) + "'");
				}
				pos++; // 跳过[

				uint8_t now_array_element_pk = 0; // 为repeated group 元素做pk

				// 遍历数组中的元素
				while (pos < json_str.length() && json_str[pos] != ']') {
					// 跳过空白和逗号
					while (pos < json_str.length() && (std::isspace(json_str[pos]) || json_str[pos] == ',')) pos++;
					if (pos >= json_str.length() || json_str[pos] == ']') break;

					if (json_str[pos] == '{') {
						// 数组元素是对象，递归解析
						pos++; // 跳过{
                        size_t current_field_pos_in_pool = json_field_pool.size();
                        json_field_pool.emplace_back(TreePointEntry{field_index, static_cast<uint16_t>(pos-1), static_cast<uint16_t>(0)}); 
						positions_by_field_id[field_index].push_back(json_field_pool.size() - 1);
						
						parse_json_object(json_str, pos, current_field_pos_in_pool, schema, pk_values, full_field_name);
						// 现在非叶子节点也有属性值了，属性值即为嵌套内主键值(目前嵌套内主键字段默认只有一个)
						json_field_pool[current_field_pos_in_pool].begin = now_array_element_pk ++;
						json_field_pool[current_field_pos_in_pool].end = 0;

						// 添加到父节点的子节点列表
						json_tree[father_pos].push_back(static_cast<uint16_t>(current_field_pos_in_pool));
					} else {
						throw std::runtime_error("Expected '{' for GROUPARRAY field, but found '" + std::string(1, json_str[pos]) + "'");
					}		
				} 			

				if (pos >= json_str.length() || json_str[pos] != ']') throw std::runtime_error("Invalid JSON");
				pos++; // 跳过]

			} else if (field_type == FieldType::ARRAY) {
				if (json_str[pos] != '[') {
					throw std::runtime_error("Expected '[' for ARRAY field, but found '" + std::string(1, json_str[pos]) + "'");
				}
				pos++; // 跳过[
				
				while (pos < json_str.length() && json_str[pos] != ']') pos++;
                size_t current_field_pos_in_pool = json_field_pool.size();
                value_end = pos + 1;
				json_field_pool.emplace_back(TreePointEntry{field_index, static_cast<uint16_t>(value_start), static_cast<uint16_t>(value_end)});
				positions_by_field_id[field_index].push_back(json_field_pool.size() - 1);
                json_tree[father_pos].push_back(static_cast<uint8_t>(current_field_pos_in_pool)); 	
				if (pos >= json_str.length() || json_str[pos] != ']') throw std::runtime_error("Invalid JSON");
				pos++; // 跳过]	
				
			} else if (field_type == FieldType::STRING) {
				// 字符串类型,当前一定是'"'开头，所以pos++跳过'"'
				pos++;
				while (pos < json_str.length() && json_str[pos] != '"') {
					if (json_str[pos] == '\\') pos++;
					pos++;
				}
				value_end = pos + 1;
				pos++; // 跳过"

				// 对于字符串类型，调整begin和end位置，去掉引号
				uint16_t adjusted_begin = static_cast<uint16_t>(value_start + 1);
				uint16_t adjusted_end = static_cast<uint16_t>(value_end - 1);

				// 创建TreePointEntry
				size_t current_field_pos_in_pool = json_field_pool.size();
				json_field_pool.emplace_back(TreePointEntry{field_index, adjusted_begin, adjusted_end});
				positions_by_field_id[field_index].push_back(json_field_pool.size() - 1);

				// 添加到父节点的子节点列表
				json_tree[father_pos].push_back(static_cast<uint16_t>(current_field_pos_in_pool));
				

			} else if (field_type == FieldType::BOOL) {
				// 布尔类型
				if (json_str.substr(pos, 4) == "true") {
					value_end = pos + 4;
					pos += 4;
				} else if (json_str.substr(pos, 5) == "false") {
					value_end = pos + 5;
					pos += 5;
				} else {
					throw std::runtime_error("Expected 'true' or 'false' for BOOL field, but found '" + json_str.substr(pos, 5) + "'");
				}

				// 创建TreePointEntry
				size_t current_field_pos_in_pool = json_field_pool.size();
				json_field_pool.emplace_back(TreePointEntry{field_index, static_cast<uint16_t>(value_start), static_cast<uint16_t>(value_end)});
				positions_by_field_id[field_index].push_back(json_field_pool.size() - 1);

				// 添加到父节点的子节点列表
				json_tree[father_pos].push_back(static_cast<uint16_t>(current_field_pos_in_pool));

			} else if (field_type == FieldType::NIL) {
				// null类型
				if (json_str.substr(pos, 4) != "null") {
					throw std::runtime_error("Expected 'null' for NIL field, but found '" + json_str.substr(pos, 4) + "'");
				}
				value_end = pos + 4;
				pos += 4;

				// 创建TreePointEntry
				size_t current_field_pos_in_pool = json_field_pool.size();
				json_field_pool.emplace_back(TreePointEntry{field_index, static_cast<uint16_t>(value_start), static_cast<uint16_t>(value_end)});
				positions_by_field_id[field_index].push_back(json_field_pool.size() - 1);

				// 添加到父节点的子节点列表
				json_tree[father_pos].push_back(static_cast<uint16_t>(current_field_pos_in_pool));

			} else {
				// 数字类型或其他
				size_t original_pos = pos;

				// 根据字段类型处理
				if (field_type == FieldType::INT64 || field_type == FieldType::DOUBLE) {
					// 数字类型，精确解析数字字符
					pos++; // 跳过第一个字符
					bool has_dot = false;
					while (pos < json_str.length()) {
						char c = json_str[pos];
						if (std::isdigit(c) || c == '-') {
							pos++;
						} else if (c == '.' && !has_dot && field_type == FieldType::DOUBLE) {
							has_dot = true;
							pos++;
						} else {
							break; // 碰到非数字字符，停止
						}
					}
					value_end = pos;
				} else {
					// 其他类型，找到分隔符
					while (pos < json_str.length() && json_str[pos] != ',' && json_str[pos] != '}') pos++;
					value_end = pos;
				}

				// 创建TreePointEntry
				size_t current_field_pos_in_pool = json_field_pool.size();
				json_field_pool.emplace_back(TreePointEntry{field_index, static_cast<uint16_t>(value_start), static_cast<uint16_t>(value_end)});
				positions_by_field_id[field_index].push_back(json_field_pool.size() - 1);

				// 添加到父节点的子节点列表
				json_tree[father_pos].push_back(static_cast<uint16_t>(current_field_pos_in_pool));
			}

			// 检查是否为主键字段
			if (std::find(schema->primary_key_fields.begin(), schema->primary_key_fields.end(), full_field_name) != schema->primary_key_fields.end()) {
				// 对于字符串值，去掉引号
				if (json_str[value_start] == '"') {
					std::string value_str = json_str.substr(value_start + 1, value_end - value_start - 2);
					pk_values.push_back(value_str);
				} else {
					std::string value_str = json_str.substr(value_start, value_end - value_start);
					pk_values.push_back(value_str);
				}
			}

            // 跳过空白
			while (pos < json_str.length() && std::isspace(json_str[pos])) pos++;
			// 跳过,
			if (pos < json_str.length() && json_str[pos] == ',') pos++;
		}
	}

	// 【优化版本】递归解析JSON对象 - 使用主键ID集合代替字符串比较
	void DocumentEntry::parse_json_object_optimized(const std::string& json_str, size_t& pos, size_t father_pos,
													 const CollectionSchema* schema, std::vector<std::string>& pk_values,
													 const std::unordered_set<uint16_t>& primary_key_ids, const std::string& prefix) {
		// 确保json_tree有足够的索引空间
		while (json_tree.size() <= father_pos) {
			json_tree.emplace_back();
		}
		pre.push_back(father_pos);

		while (pos < json_str.length()) {
			// 【优化3】使用更快的空白跳过
			while (pos < json_str.length() && static_cast<unsigned char>(json_str[pos]) <= 32) pos++;
			if (pos >= json_str.length()) break;
			if (json_str[pos] == '}') {
				pos++; // 跳过}
				break;
			}

			// 解析字段名
			if (json_str[pos] != '"') throw std::runtime_error("Invalid JSON");
			pos++; // 跳过"
			size_t field_name_start = pos;
			while (pos < json_str.length() && json_str[pos] != '"') pos++;
			std::string field_name = json_str.substr(field_name_start, pos - field_name_start);
			pos++; // 跳过"

			// 跳过:和空白
			while (pos < json_str.length() && (static_cast<unsigned char>(json_str[pos]) <= 32 || json_str[pos] == ':')) pos++;

			// 解析值
			size_t value_start = pos;
			size_t value_end = pos;

			// 构建完整的字段路径（这里仍然需要字符串拼接，但可以后续优化）
			std::string full_field_name;
			if (prefix.empty()) {
				full_field_name = field_name;
			} else {
				// 【优化4】预分配空间避免多次分配
				full_field_name.reserve(prefix.size() + field_name.size() + 1);
				full_field_name = prefix;
				full_field_name += '.';
				full_field_name += field_name;
			}

			// 获取字段索引和类型
			auto field_it = schema->field_index.find(full_field_name);
			if (field_it == schema->field_index.end()) {
				throw std::runtime_error("Field '" + full_field_name + "' not found in schema");
			}
			uint16_t field_index = static_cast<uint16_t>(field_it->second);
			FieldType field_type = static_cast<FieldType>(schema->fields[field_it->second].type);

			// 根据字段类型处理
			if (field_type == FieldType::GROUP) {
				// 对象类型
				if (json_str[pos] != '{') {
					throw std::runtime_error("Expected '{' for GROUP field");
				}
				pos++; // 跳过{
                size_t current_field_pos_in_pool = json_field_pool.size();
                json_field_pool.emplace_back(TreePointEntry{field_index, static_cast<uint16_t>(value_start), static_cast<uint16_t>(0)});
				positions_by_field_id[field_index].push_back(json_field_pool.size() - 1);
				parse_json_object_optimized(json_str, pos, current_field_pos_in_pool, schema, pk_values, primary_key_ids, full_field_name);

				json_field_pool[current_field_pos_in_pool].end = pos;
				// 添加到父节点的子节点列表
				json_tree[father_pos].push_back(static_cast<uint16_t>(current_field_pos_in_pool));

			} else if (field_type == FieldType::GROUPARRAY) {
				// 数组类型
				if (json_str[pos] != '[') {
					throw std::runtime_error("Expected '[' for ARRAY field");
				}
				pos++; // 跳过[

				uint8_t now_array_element_pk = 0;

				// 遍历数组中的元素
				while (pos < json_str.length() && json_str[pos] != ']') {
					// 跳过空白和逗号
					while (pos < json_str.length() && (static_cast<unsigned char>(json_str[pos]) <= 32 || json_str[pos] == ',')) pos++;
					if (pos >= json_str.length() || json_str[pos] == ']') break;

					if (json_str[pos] == '{') {
						// 数组元素是对象，递归解析
						pos++; // 跳过{
                        size_t current_field_pos_in_pool = json_field_pool.size();
                        json_field_pool.emplace_back(TreePointEntry{field_index, static_cast<uint16_t>(pos-1), static_cast<uint16_t>(0)});
						positions_by_field_id[field_index].push_back(json_field_pool.size() - 1);

						parse_json_object_optimized(json_str, pos, current_field_pos_in_pool, schema, pk_values, primary_key_ids, full_field_name);

						json_field_pool[current_field_pos_in_pool].begin = now_array_element_pk++;
						json_field_pool[current_field_pos_in_pool].end = 0;

						// 添加到父节点的子节点列表
						json_tree[father_pos].push_back(static_cast<uint16_t>(current_field_pos_in_pool));
					} else {
						throw std::runtime_error("Expected '{' for GROUPARRAY field");
					}
				}

				if (pos >= json_str.length() || json_str[pos] != ']') throw std::runtime_error("Invalid JSON");
				pos++; // 跳过]

			} else if (field_type == FieldType::ARRAY) {
				if (json_str[pos] != '[') {
					throw std::runtime_error("Expected '[' for ARRAY field");
				}
				pos++; // 跳过[

				while (pos < json_str.length() && json_str[pos] != ']') pos++;
                size_t current_field_pos_in_pool = json_field_pool.size();
                value_end = pos + 1;
				json_field_pool.emplace_back(TreePointEntry{field_index, static_cast<uint16_t>(value_start), static_cast<uint16_t>(value_end)});
				positions_by_field_id[field_index].push_back(json_field_pool.size() - 1);
                json_tree[father_pos].push_back(static_cast<uint8_t>(current_field_pos_in_pool));
				if (pos >= json_str.length() || json_str[pos] != ']') throw std::runtime_error("Invalid JSON");
				pos++; // 跳过]

			} else if (field_type == FieldType::STRING) {
				// 字符串类型,当前一定是'"'开头，所以pos++跳过'"'
				pos++;
				while (pos < json_str.length() && json_str[pos] != '"') {
					if (json_str[pos] == '\\') pos++;
					pos++;
				}
				value_end = pos + 1;
				pos++; // 跳过"

				// 对于字符串类型，调整begin和end位置，去掉引号
				uint16_t adjusted_begin = static_cast<uint16_t>(value_start + 1);
				uint16_t adjusted_end = static_cast<uint16_t>(value_end - 1);

				// 创建TreePointEntry
				size_t current_field_pos_in_pool = json_field_pool.size();
				json_field_pool.emplace_back(TreePointEntry{field_index, adjusted_begin, adjusted_end});
				positions_by_field_id[field_index].push_back(json_field_pool.size() - 1);

				// 添加到父节点的子节点列表
				json_tree[father_pos].push_back(static_cast<uint16_t>(current_field_pos_in_pool));

			} else if (field_type == FieldType::BOOL) {
				// 布尔类型
				if (json_str.substr(pos, 4) == "true") {
					value_end = pos + 4;
					pos += 4;
				} else if (json_str.substr(pos, 5) == "false") {
					value_end = pos + 5;
					pos += 5;
				} else {
					throw std::runtime_error("Expected 'true' or 'false' for BOOL field");
				}

				// 创建TreePointEntry
				size_t current_field_pos_in_pool = json_field_pool.size();
				json_field_pool.emplace_back(TreePointEntry{field_index, static_cast<uint16_t>(value_start), static_cast<uint16_t>(value_end)});
				positions_by_field_id[field_index].push_back(json_field_pool.size() - 1);

				// 添加到父节点的子节点列表
				json_tree[father_pos].push_back(static_cast<uint16_t>(current_field_pos_in_pool));

			} else if (field_type == FieldType::NIL) {
				// null类型
				if (json_str.substr(pos, 4) != "null") {
					throw std::runtime_error("Expected 'null' for NIL field");
				}
				value_end = pos + 4;
				pos += 4;

				// 创建TreePointEntry
				size_t current_field_pos_in_pool = json_field_pool.size();
				json_field_pool.emplace_back(TreePointEntry{field_index, static_cast<uint16_t>(value_start), static_cast<uint16_t>(value_end)});
				positions_by_field_id[field_index].push_back(json_field_pool.size() - 1);

				// 添加到父节点的子节点列表
				json_tree[father_pos].push_back(static_cast<uint16_t>(current_field_pos_in_pool));

			} else {
				// 数字类型或其他
				size_t original_pos = pos;

				// 根据字段类型处理
				if (field_type == FieldType::INT64 || field_type == FieldType::DOUBLE) {
					// 数字类型，精确解析数字字符
					pos++; // 跳过第一个字符
					bool has_dot = false;
					while (pos < json_str.length()) {
						char c = json_str[pos];
						if (std::isdigit(c) || c == '-') {
							pos++;
						} else if (c == '.' && !has_dot && field_type == FieldType::DOUBLE) {
							has_dot = true;
							pos++;
						} else {
							break; // 碰到非数字字符，停止
						}
					}
					value_end = pos;
				} else {
					// 其他类型，找到分隔符
					while (pos < json_str.length() && json_str[pos] != ',' && json_str[pos] != '}') pos++;
					value_end = pos;
				}

				// 创建TreePointEntry
				size_t current_field_pos_in_pool = json_field_pool.size();
				json_field_pool.emplace_back(TreePointEntry{field_index, static_cast<uint16_t>(value_start), static_cast<uint16_t>(value_end)});
				positions_by_field_id[field_index].push_back(json_field_pool.size() - 1);

				// 添加到父节点的子节点列表
				json_tree[father_pos].push_back(static_cast<uint16_t>(current_field_pos_in_pool));

				// 【优化5】使用主键ID集合代替字符串查找
				if (primary_key_ids.count(field_index)) {
					std::string value_str = json_str.substr(value_start, value_end - value_start);
					pk_values.push_back(value_str);
				}
			}

			// 跳过空白
			while (pos < json_str.length() && static_cast<unsigned char>(json_str[pos]) <= 32) pos++;
			// 跳过,
			if (pos < json_str.length() && json_str[pos] == ',') pos++;
		}
	}
}
