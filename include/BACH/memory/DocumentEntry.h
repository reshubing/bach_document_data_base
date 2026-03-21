#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <memory>
#include <set>
#include <unordered_set>
#include "BACH/utils/types.h"

using namespace std;

namespace BACH
{
	// 前向声明
	struct CollectionSchema;

	struct TreePointEntry{
        uint16_t field_type_index;//代表这个字段在CollectionSchema的field_index中的索引
        uint32_t begin;//代表这个字段在string中的起始位置，非叶子节点时复用为group唯一值
        uint32_t end;//代表这个字段在string中的结束位置
        //[begin,end)
    };

    // 文档条目
	struct DocumentEntry
	{
		doc_id_t doc_id;           // 集合内文档ID
		document_t content;        // JSON字符串
		time_t timestamp;          // 时间戳（版本标识）
		bool deleted;              // 删除标记
		idx_t prev_version;        // 指向旧版本的pool索引，NONE表示无旧版本
        vector<vector<uint16_t>> json_tree; //json_tree[i]数组代表json_field_pool中的第i个元素的子节点在json_field_pool中的索引
		vector<uint16_t> pre; //pre[i]代表json_field_pool中的第i个元素的父节点在json_field_pool中的索引，INT16_MAX表示根节点
        vector<TreePointEntry> json_field_pool;
		vector<vector<size_t>> positions_by_field_id; // 按照field_type_index存储的json_field_pool中的索引列表, positions_by_field_id[i]代表field_type_index为i的所有节点在json_field_pool中的索引列表

		DocumentEntry() : doc_id(0), timestamp(0), deleted(false), prev_version(NONEINDEX), json_tree(), json_field_pool() {}
		DocumentEntry(doc_id_t id, const document_t& doc, time_t ts, idx_t prev = NONEINDEX)
			: doc_id(id), content(doc), timestamp(ts), deleted(false), prev_version(prev), json_tree(), json_field_pool() {}

		size_t get_memory_usage() const {
			size_t usage = sizeof(DocumentEntry) + content.size();

			// 计算json_tree的内存占用
			usage += json_tree.capacity() * sizeof(vector<uint16_t>);
			for (const auto& subtree : json_tree) {
				usage += subtree.capacity() * sizeof(uint16_t);
			}

			// 计算json_field_pool的内存占用
			usage += json_field_pool.capacity() * sizeof(TreePointEntry);

			return usage;
		}

		string get_field_value(size_t point_index_in_json_tree) const {
			TreePointEntry entry=json_field_pool[point_index_in_json_tree];
			string result=content.substr(entry.begin,entry.end-entry.begin);
			return result;
		}

		// 对于lca来说，其value值存放在TreePointEntry的begin这个值上面
		uint16_t get_lca_field_value(size_t point_index_in_json_tree) const {
			TreePointEntry entry=json_field_pool[point_index_in_json_tree];
			return static_cast<uint16_t>(entry.begin);
		}

		// 解析JSON并构建树结构，返回主键值
		PrimaryKeyValue parse_doc_value(const std::string& json_str, const struct CollectionSchema* schema);

		// 对json_tree进行排序，按照field_type_index排序
		void sort_json_tree();

		// 将当前entry与另外一个entry进行合并
		std::shared_ptr<DocumentEntry> merger_entry(std::shared_ptr<DocumentEntry> other_entry);

	private:
		// 比较两个子树的辅助函数
		bool compare_subtrees(uint16_t a, uint16_t b) const;

		// 递归解析JSON对象（原始版本，向后兼容）
		void parse_json_object(const std::string& json_str, size_t& pos, size_t father_pos,
							   const struct CollectionSchema* schema, std::vector<std::string>& pk_values,
							   const std::string& prefix = "", size_t* pk_begin_pos_in_nested_object = nullptr,
							   size_t* pk_end_pos_in_nested_object = nullptr, uint16_t* next_group_node_pk = nullptr);

		// 优化的JSON解析方法
		void parse_json_object_optimized(const std::string& json_str, size_t& pos, size_t father_pos,
										  const struct CollectionSchema* schema, std::vector<std::string>& pk_values,
										  const std::unordered_set<uint16_t>& primary_key_ids, const std::string& prefix,
										  uint16_t& next_group_node_pk);
	};

	// ==================== DocumentEntryParser ====================
	// 依附于DocumentEntry，执行树遍历操作（内层处理）
	class DocumentEntryParser
	{
	private:
		DocumentEntry* entry;
		std::shared_ptr<CollectionSchema> schema;
		size_t tree_index = 0;  // 当前在json_field_pool中的位置

		// 树结构遍历状态
		struct TreeNodeState {
			size_t child_count;
			size_t current_child = 0;
		};
		std::vector<TreeNodeState> tree_stack;

	public:
		DocumentEntryParser(DocumentEntry* e, std::shared_ptr<CollectionSchema> s)
			: entry(e), schema(s) {}

		// 树结构接口
		void getNextDocTreeStructure() {
			tree_index = 0;  // 从根节点开始
			tree_stack.clear();
			if (entry && !entry->json_tree.empty()) {
				tree_stack.push_back({entry->json_tree[0].size(), 0});
			}
		}

		// 获取当前节点的子节点数量
		size_t getCurrentChildCount() const {
			if (!entry || tree_index >= entry->json_tree.size()) return 0;
			return entry->json_tree[tree_index].size();
		}

		// 获取当前节点的field_id
		field_type_t getCurrentFieldId() const {
			if (!entry || tree_index >= entry->json_field_pool.size()) return 0;
			return entry->json_field_pool[tree_index].field_type_index;
		}

		// 移动到下一个节点（关键：处理栈的push/pop）
		void incrementTreeIndex() {
			if (!entry || tree_stack.empty()) return;

			// 增加栈顶的current_child
			tree_stack.back().current_child++;

			// 检查当前节点的子节点是否都已访问
			while (!tree_stack.empty() && tree_stack.back().current_child > tree_stack.back().child_count) {
				tree_stack.pop_back();  // 返回父节点
				if (!tree_stack.empty()) {
					tree_stack.back().current_child++;  // 父节点继续处理下一个子节点
				}
			}
			

			// 移动到下一个节点
			if (!tree_stack.empty()) {
				size_t parent_idx = tree_stack.size() - 1;
				size_t child_idx = tree_stack[parent_idx].current_child;
				size_t next_node_idx = entry->json_tree[tree_index][child_idx - 1];
				tree_index = next_node_idx;

				// 将新节点压栈
				tree_stack.push_back({entry->json_tree[tree_index].size(), 0});
			}
		}

		// 判断字段是否为null
		bool getNextValueIsNull(field_type_t field_id) {
			if (!entry || tree_index >= entry->json_field_pool.size()) return true;
			auto& point = entry->json_field_pool[tree_index];
			(void)field_id;
			return point.end == static_cast<uint32_t>(-1);
		}

		// 获取字段值（根据类型T返回相应类型）
		template<typename T>
		std::pair<bool, T> getNextFieldValue(field_type_t field_id, time_t time) {
			if (!entry || tree_index >= entry->json_field_pool.size()) {
				return std::make_pair(false, T{});
			}

			// 检查删除标记
			bool not_deleted = (entry->timestamp <= time);

			auto& point = entry->json_field_pool[tree_index];

			if constexpr (std::is_same_v<T, std::string>) {
				// 字符串类型：从content中获取
				std::string value = entry->content.substr(point.begin, point.end - point.begin);
				return std::make_pair(not_deleted, value);
			} else if constexpr (std::is_same_v<T, int32_t>) {
				// 非叶子节点的唯一值存储在 point.begin 中；叶子 INT32 则从 content 中解析。
				if (tree_index < entry->json_tree.size()) {
					int32_t value = static_cast<int32_t>(point.begin);
					return std::make_pair(not_deleted, value);
				}
				std::string value_str = entry->content.substr(point.begin, point.end - point.begin);
				if (value_str.empty()) {
					return std::make_pair(false, T{});
				}
				return std::make_pair(not_deleted, static_cast<int32_t>(std::stoi(value_str)));
			} else if constexpr (std::is_same_v<T, uint8_t>) {
				uint8_t value = static_cast<uint8_t>(point.begin);
				return std::make_pair(not_deleted, value);
			} else {
				// 其他类型：从content中获取字符串并转换
				std::string value_str = entry->content.substr(point.begin, point.end - point.begin);
				if (value_str.empty()) {
					return std::make_pair(false, T{});
				}
				// 简单的字符串转换（可以根据需要扩展）
				if constexpr (std::is_same_v<T, int64_t>) {
					return std::make_pair(not_deleted, static_cast<int64_t>(std::stoll(value_str)));
				} else if constexpr (std::is_same_v<T, double>) {
					return std::make_pair(not_deleted, std::stod(value_str));
				} else if constexpr (std::is_same_v<T, bool>) {
					return std::make_pair(not_deleted, value_str == "true" || value_str == "1");
				}
				return std::make_pair(false, T{});
			}
		}
	};
}
