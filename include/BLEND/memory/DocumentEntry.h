#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <memory>
#include <set>
#include <cstdlib>
#include <string_view>
#include <unordered_set>
#include <iostream>
#include "BLEND/utils/types.h"

using namespace std;

namespace BLEND
{
	// 前向声明
	struct CollectionSchema;

	struct TreePointEntry{
        uint16_t field_type_index;//代表这个字段在CollectionSchema的field_index中的索引
        uint32_t begin;//叶子：字段在string中的起始位置；非叶子(lca)：该元素的对齐pk(数组下标)
        uint32_t end;//代表这个字段在string中的结束位置
        //[begin,end)
    };

    // null 叶子约定：end == 0xFFFF 表示 null（与 DocumentSSTableBuilder / 内存查询路径一致）。
    // null 叶子不计入列存 field_type_count，但计入 field_type_include_null_count，null_mask 置 0。
    static constexpr uint32_t NULL_LEAF_END = static_cast<uint32_t>(static_cast<uint16_t>(-1));
    // 引用叶以 begin 索引 inherited_values；end 不使用普通的内容偏移。
    static constexpr uint32_t REF_LEAF_END = UINT32_MAX - 1;

    // 文档条目
	struct DocumentEntry
	{
		doc_id_t doc_id;           // 集合内文档ID
		document_t content;
		struct LeafSlice {
			std::shared_ptr<const document_t> bytes;
			uint32_t begin, end;
		};
		std::shared_ptr<const document_t> shared_content;
		std::vector<LeafSlice> inherited_values;

		const document_t& local_content() const {
			return shared_content ? *shared_content : content;
		}
		void freeze_content() {
			if (!shared_content) shared_content = std::make_shared<const document_t>(std::move(content));
		}
		std::string read_leaf_value(const TreePointEntry& point) const {
			if (point.end == NULL_LEAF_END) return {};
			if (point.end == REF_LEAF_END) {
				const auto& slice = inherited_values.at(point.begin);
				return slice.bytes->substr(slice.begin, slice.end - slice.begin);
			}
			const auto& bytes = local_content();
			return point.begin <= point.end && point.end <= bytes.size()
				? bytes.substr(point.begin, point.end - point.begin) : std::string();
		}
		void materialize_content();
		std::string materialized_content() const;
		static bool partial_column_updates_enabled() {
			const char* mode = std::getenv("BLEND_PARTIAL_COLUMN_UPDATE");
			return mode && std::string_view(mode) == "1";
		}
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

		string get_field_value(size_t point_index_in_json_tree) const {
			return read_leaf_value(json_field_pool[point_index_in_json_tree]);
		}

		// 对于lca来说，其对齐pk(数组下标)存放在TreePointEntry的begin这个值上面
		uint32_t get_lca_field_value(size_t point_index_in_json_tree) const {
			TreePointEntry entry=json_field_pool[point_index_in_json_tree];
			return static_cast<uint32_t>(entry.begin);
		}

		// 读取某个 GROUPARRAY(lca) 元素节点的"业务key"值：
		// 即该元素的嵌套主键子字段(schema 指定)的值，按 32 位整型返回。
		// nested_pk_field_id 为该 lca 字段对应的嵌套主键子字段 field_id；
		// 若找不到子节点或无法解析，返回 has=false。
		std::pair<bool, uint32_t> get_lca_business_key(
			size_t lca_pool_index, field_type_t nested_pk_field_id) const {
			if (nested_pk_field_id == static_cast<field_type_t>(-1)) {
				return std::make_pair(false, 0u);
			}
			if (lca_pool_index >= json_tree.size()) {
				return std::make_pair(false, 0u);
			}
			for (uint16_t child : json_tree[lca_pool_index]) {
				if (child >= json_field_pool.size()) continue;
				const TreePointEntry& c = json_field_pool[child];
				if (c.field_type_index != nested_pk_field_id) continue;
				if (c.end == NULL_LEAF_END) return std::make_pair(false, 0u); // null（引用型位置交给 read_leaf_value）
				std::string s = read_leaf_value(c);
				if (s.empty()) return std::make_pair(false, 0u);
				try {
					long long v = std::stoll(s);
					return std::make_pair(true, static_cast<uint32_t>(v));
				} catch (...) {
					return std::make_pair(false, 0u);
				}
			}
			return std::make_pair(false, 0u);
		}

		// 解析JSON并构建树结构，返回主键值。
		// complete_group_arrays=true 用于完整文档：缺失/空 GROUPARRAY 按设计
		// 补一个占位 GROUP 并递归补齐 null leaf；partial update 传 false，
		// 顶层未提供的 GROUPARRAY 才不会被误认为更新内容。
		PrimaryKeyValue parse_doc_value(const std::string& json_str, const struct CollectionSchema* schema,
			bool complete_group_arrays = true);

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
							   const std::string& prefix = "", size_t* pk_begin_pos_in_nested_object = nullptr, size_t* pk_end_pos_in_nested_object = nullptr);

		// 优化的JSON解析方法
		void parse_json_object_optimized(const std::string& json_str, size_t& pos, size_t father_pos,
										 const struct CollectionSchema* schema, std::vector<std::string>& pk_values,
										 const std::unordered_set<uint16_t>& primary_key_ids, const std::string& prefix,
										 bool complete_group_arrays);

		// Schema 驱动补全：为 JSON 中缺失的叶子字段补 null 节点（end=NULL_LEAF_END），
		// 为缺失的 GROUP 容器递归补全其下所有叶子为 null。
		// GROUPARRAY 缺失/为空时补一个占位 GROUP，并递归补齐 null leaf。
		void fill_missing_schema_fields(size_t father_pos, const struct CollectionSchema* schema,
			bool complete_group_arrays);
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
			size_t parent_tree_index = 0;  // 父节点的tree_index，用于访问兄弟列表
			size_t node_tree_index = 0;    // 当前节点自己的tree_index，用于访问子节点列表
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
				// 根节点：parent_tree_index=0, node_tree_index=0
				tree_stack.push_back({entry->json_tree[0].size(), 0, 0, 0});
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

		// 获取当前节点在json_tree中的索引
		size_t getCurrentTreeIndex() const {
			return tree_index;
		}

		// 获取底层 DocumentEntry 指针（用于直接 DFS 遍历，绕过脆弱的栈导航）
		DocumentEntry* getEntry() const {
			return entry;
		}

		// 设置当前节点在json_tree中的索引（用于直接跳转）
		void setTreeIndex(size_t idx) {
			tree_index = idx;
		}

		// 保存当前遍历状态
		struct ParserState {
			size_t tree_index;
			std::vector<TreeNodeState> tree_stack;
		};

		ParserState saveState() const {
			return {tree_index, tree_stack};
		}

		void restoreState(const ParserState& state) {
			tree_index = state.tree_index;
			tree_stack = state.tree_stack;
		}

		// Debug: 打印当前状态
		void debugPrintState(const std::string& label) const {
			std::cerr << "[PARSER " << label << "] tree_index=" << tree_index
			          << " stack_size=" << tree_stack.size();
			if (!tree_stack.empty()) {
				std::cerr << " top={child_count=" << tree_stack.back().child_count
				          << ", current_child=" << tree_stack.back().current_child
				          << ", parent_tree_idx=" << tree_stack.back().parent_tree_index
				          << ", node_tree_idx=" << tree_stack.back().node_tree_index << "}";
			}
			std::cerr << " field_id=" << getCurrentFieldId() << std::endl;
		}

		// 移动到当前节点的第child_idx个子节点（0-indexed）
		// 这会保持遍历栈，以便后续使用incrementTreeIndex进行兄弟节点导航
		void moveToChild(size_t child_idx) {
			if (!entry || tree_index >= entry->json_tree.size()) return;
			if (child_idx >= entry->json_tree[tree_index].size()) return;

			// 保存当前节点的tree_index - 这是新子节点的父节点索引
			size_t parent_node_tree_idx = tree_index;

			// 获取子节点在json_field_pool中的索引
			size_t child_node_idx = entry->json_tree[tree_index][child_idx];

			// Validate child_node_idx before using it
			if (child_node_idx >= entry->json_tree.size()) {
				// Invalid child index - this indicates data corruption
				return;
			}

			tree_index = child_node_idx;

			// 更新栈：将当前节点的current_child设置为child_idx+1（因为incrementTreeIndex使用1-indexed）
			// 然后压入新节点的信息
			if (!tree_stack.empty()) {
				tree_stack.back().current_child = child_idx + 1;  // 更新父节点的current_child
			}
			// 压入新节点的信息
			// parent_tree_index是父节点的tree_index，用于incrementTreeIndex访问兄弟列表
			// node_tree_index是新节点自己的tree_index，用于后续访问子节点列表
			tree_stack.push_back({entry->json_tree[tree_index].size(), 0, parent_node_tree_idx, tree_index});
		}

		// 检查遍历是否已经完成
		bool isExhausted() const {
			return tree_stack.empty();
		}

		// 移动到下一个节点（关键：处理栈的push/pop）
		void incrementTreeIndex() {
			if (!entry || tree_stack.empty()) {
				return;
			}

			// 弹出当前节点
			tree_stack.pop_back();

			// 如果栈为空，遍历结束
			if (tree_stack.empty()) {
				return;
			}

			// 增加父节点的current_child
			tree_stack.back().current_child++;

			// 检查父节点的所有子节点是否都已访问
			while (!tree_stack.empty() && tree_stack.back().current_child > tree_stack.back().child_count) {
				tree_stack.pop_back();  // 返回上一级
				if (!tree_stack.empty()) {
					tree_stack.back().current_child++;  // 继续处理下一个子节点
				}
			}

			// 移动到下一个节点
			if (!tree_stack.empty()) {
				size_t parent_idx = tree_stack.size() - 1;
				size_t child_idx = tree_stack[parent_idx].current_child;
				// 关键：使用父节点的node_tree_index来访问其子节点列表
				size_t parent_node_tree_idx = tree_stack[parent_idx].node_tree_index;

				// 边界检查
				if (parent_node_tree_idx < entry->json_tree.size() &&
				    child_idx > 0 && child_idx <= entry->json_tree[parent_node_tree_idx].size()) {
					size_t next_node_idx = entry->json_tree[parent_node_tree_idx][child_idx - 1];
					tree_index = next_node_idx;

					// 将新节点压栈
					// parent_tree_index是父节点的tree_index（用于访问兄弟列表）
					// node_tree_index是新节点自己的tree_index（用于后续访问子节点）
					tree_stack.push_back({entry->json_tree[tree_index].size(), 0, parent_node_tree_idx, tree_index});
				}
			}
		}

		// 新方法：直接移动到下一个兄弟节点（不使用栈管理）
		// 参数：parent_tree_index - 父节点的tree_index
		//       sibling_index - 当前是第几个子节点（0-indexed），函数会移动到第sibling_index+1个子节点
		void moveToNextSibling(size_t parent_tree_index, size_t sibling_index) {
			if (!entry) return;

			size_t next_sibling_index = sibling_index + 1;
			// 检查是否还有更多兄弟节点
			if (next_sibling_index < entry->json_tree[parent_tree_index].size()) {
				tree_index = entry->json_tree[parent_tree_index][next_sibling_index];
			}
		}

		// 获取当前节点的父节点的tree_index
		// 注意：这需要在调用时栈中有正确的信息
		// 栈的结构：[root, level1, level2, ...]
		// 当前节点在 levelN，其父节点是 levelN-1
		// parent_tree_index 存储在当前 entry 中，但可能因为各种操作而不准确
		// 更可靠的方法是从栈的上一层级获取
		size_t getParentTreeIndex() const {
			if (tree_stack.size() >= 2) {
				// 父节点是栈顶下一层的节点
				// 但我们需要的是父节点的 tree_index（用于访问 json_tree）
				// 由于栈中不直接存储 tree_index，我们使用 parent_tree_index
				// 栈顶 entry 的 parent_tree_index 应该是栈顶-1 entry 所代表节点的 tree_index
				// 但实际上 parent_tree_index 存的是 moveToChild 时的 tree_index
				// 所以栈顶的 parent_tree_index 就是父节点的 tree_index
				return tree_stack.back().parent_tree_index;
			}
			// 栈只有1层或为空，父节点是根节点
			return 0;
		}

		// 获取父节点的子节点数量
		size_t getParentChildCount() const {
			if (!entry || tree_stack.empty()) return 0;
			size_t parent_idx = tree_stack.back().parent_tree_index;
			if (parent_idx >= entry->json_tree.size()) return 0;
			return entry->json_tree[parent_idx].size();
		}

		// 直接移动到指定父节点的第child_index个子节点，并正确更新栈
		// 这会替换当前栈顶entry以反映新的位置
		void moveToSibling(size_t parent_tree_index, size_t sibling_index) {
			if (!entry || parent_tree_index >= entry->json_tree.size()) return;
			if (sibling_index >= entry->json_tree[parent_tree_index].size()) return;

			tree_index = entry->json_tree[parent_tree_index][sibling_index];

			// 更新栈顶以反映新位置
			// 我们需要替换栈顶entry为新的兄弟节点
			if (!tree_stack.empty()) {
				// 弹出旧的entry
				tree_stack.pop_back();
				// 压入新的entry
				// parent_tree_index是父节点的tree_index（用于访问兄弟列表）
				// node_tree_index是新节点自己的tree_index（用于后续访问子节点）
				tree_stack.push_back({entry->json_tree[tree_index].size(),
				                      static_cast<uint16_t>(sibling_index + 1),  // current_child = sibling_index + 1 (1-indexed)
				                      static_cast<uint16_t>(parent_tree_index),
				                      static_cast<uint16_t>(tree_index)});
			}
		}

		// 判断字段是否为null
		bool getNextValueIsNull(field_type_t field_id) {
			if (!entry || tree_index >= entry->json_field_pool.size()) return true;
			auto& point = entry->json_field_pool[tree_index];
			return point.end == NULL_LEAF_END;  // end == 0xFFFF 表示null（与 builder 一致）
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
				return std::make_pair(not_deleted, entry->read_leaf_value(point));
			} else if constexpr (std::is_same_v<T, uint8_t>) {
				if (!entry->json_tree[tree_index].empty())
					return std::make_pair(not_deleted, static_cast<uint8_t>(point.begin));
				const auto value = entry->read_leaf_value(point);
				if (value.empty()) return std::make_pair(false, T{});
				return std::make_pair(not_deleted, static_cast<uint8_t>(std::stoul(value)));
			} else {
				// 其他类型：从content中获取字符串并转换
				std::string value_str = entry->read_leaf_value(point);
				if (value_str.empty()) {
					return std::make_pair(false, T{});
				}
				// 简单的字符串转换（可以根据需要扩展）
				if constexpr (std::is_same_v<T, int32_t>) {
					return std::make_pair(not_deleted, static_cast<int32_t>(std::stoi(value_str)));
				} else if constexpr (std::is_same_v<T, int64_t>) {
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
