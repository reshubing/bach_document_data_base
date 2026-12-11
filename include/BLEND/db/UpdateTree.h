#pragma once

#include <vector>
#include <stack>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include "BLEND/utils/types.h"
#include "BLEND/memory/DocumentEntry.h"
#include "BLEND/memory/DocumentCollectionManager.h"

namespace BLEND
{
	/**
	 * UpdateTree: 更新查找树
	 * 
	 * 将 update_json 解析成的 DocumentEntry 的树结构转化为带权重的查找树。
	 * 每个非叶子节点的权重 = 其子树中未处理的叶子节点数。
	 * 通过与存储层的树进行归并遍历，实现高效的更新字段定位。
	 * 
	 * 优势：
	 * 1. 共享前缀天然合并，无重复存储
	 * 2. 归并DFS同步遍历，每层只遍历一次
	 * 3. 权重传播实现快速剪枝（weight=0的子树跳过）
	 * 4. 根节点weight=0即为全局终止条件
	 */

	struct UpdateTreeNode {
		field_type_t field_id;              // 字段ID (field_type_index in schema)
		uint32_t pk_value;                  // 非叶子(lca)节点的"业务key"值（用于跨层匹配）
		uint32_t ordinal = 0;               // 同父同字段子节点中的位置（位置式匹配用）
		bool has_business_key = false;      // 非叶子节点是否成功解析出业务key
		bool is_leaf;                       // 是否是叶子节点
		int weight;                         // 子树中未处理的叶子节点数

		// 叶子节点的状态
		bool found = false;                 // 是否已找到（在存储层中命中）
		bool is_new = false;                // 是否是新增字段（存储层中不存在）

		// 非叶子(lca)节点的 pk 解析状态：
		bool pk_resolved = false;           // 是否已在某存储层匹配到已有元素
		uint32_t resolved_pk = 0;           // 匹配到的存储层对齐 pk（复用）
		int64_t group_max_pk = -1;          // 同父同字段下、存储层已存在的最大 pk（跨层累计），用于新增追加

		// 节点在 update_entry 中的信息（用于后续写入）
		size_t entry_pool_index = 0;        // 对应 DocumentEntry::json_field_pool 中的索引

		// 树结构
		std::vector<size_t> children;       // 子节点在 UpdateTree::nodes 中的索引
		size_t parent;                      // 父节点在 UpdateTree::nodes 中的索引

		UpdateTreeNode() : field_id(0), pk_value(0), is_leaf(true), weight(0),
		                   found(false), is_new(false), entry_pool_index(0), parent(0) {}
	};

	class UpdateTree {
	public:
		std::vector<UpdateTreeNode> nodes;  // 所有节点（索引0为根）
		int total_remaining = 0;            // = nodes[0].weight，根的权重

		UpdateTree() = default;

		/**
		 * 从 DocumentEntry 构建 UpdateTree
		 * 将 entry 的 json_tree 结构转化为带权重的更新查找树
		 */
		void buildFromEntry(const DocumentEntry& entry, const CollectionSchema* schema) {
			if (entry.json_tree.empty() || entry.json_field_pool.empty()) {
				return;
			}

			// 用BFS/DFS将entry的树结构转化为UpdateTree
			nodes.clear();
			buildNodeRecursive(entry, schema, 0, SIZE_MAX);

			// 计算权重（从叶子向上传播）
			computeWeights(0);
			total_remaining = nodes.empty() ? 0 : nodes[0].weight;
		}

		/**
		 * 标记某个叶子已找到（在存储层中命中），并向上传播权重
		 */
		void markLeafDone(size_t leaf_idx) {
			if (leaf_idx >= nodes.size() || nodes[leaf_idx].found) return;
			nodes[leaf_idx].found = true;

			// 向上传播权重
			propagateWeightUp(leaf_idx);
			total_remaining = nodes[0].weight;
		}

		/**
		 * 标记某个叶子为新增字段（存储层不存在该路径）
		 */
		void markLeafNew(size_t leaf_idx) {
			if (leaf_idx >= nodes.size() || nodes[leaf_idx].found) return;
			nodes[leaf_idx].is_new = true;
			markLeafDone(leaf_idx);
		}

		/**
		 * 标记整个子树为新增（存储层不存在该路径的所有叶子都是新增）
		 */
		void markSubtreeNew(size_t node_idx) {
			if (node_idx >= nodes.size()) return;
			auto& node = nodes[node_idx];
			if (node.weight == 0) return;  // 已全部处理

			if (node.is_leaf) {
				if (!node.found) {
					markLeafNew(node_idx);
				}
				return;
			}
			for (size_t child_idx : node.children) {
				if (nodes[child_idx].is_leaf && nodes[child_idx].found) continue;
				if (!nodes[child_idx].is_leaf && nodes[child_idx].weight == 0) continue;
				markSubtreeNew(child_idx);
				if (node.weight == 0) break;  // 已全部标完
			}
		}

		/**
		 * 检查是否所有叶子都已处理完
		 */
		bool allDone() const { return total_remaining == 0; }

		/**
		 * 获取所有标记为新增的叶子节点索引
		 */
		std::vector<size_t> getNewLeaves() const {
			std::vector<size_t> result;
			for (size_t i = 0; i < nodes.size(); ++i) {
				if (nodes[i].is_leaf && nodes[i].is_new) {
					result.push_back(i);
				}
			}
			return result;
		}

		/**
		 * 获取所有已找到（命中存储层）的叶子节点索引
		 */
		std::vector<size_t> getFoundLeaves() const {
			std::vector<size_t> result;
			for (size_t i = 0; i < nodes.size(); ++i) {
				if (nodes[i].is_leaf && nodes[i].found && !nodes[i].is_new) {
					result.push_back(i);
				}
			}
			return result;
		}

	private:
		/**
		 * 递归构建节点
		 */
		size_t buildNodeRecursive(const DocumentEntry& entry, const CollectionSchema* schema,
		                          size_t entry_pool_idx, size_t parent_idx) {
			size_t current_idx = nodes.size();
			nodes.emplace_back();

			auto& node = nodes[current_idx];
			const auto& pool_entry = entry.json_field_pool[entry_pool_idx];
			node.field_id = pool_entry.field_type_index;
			node.entry_pool_index = entry_pool_idx;
			node.parent = (parent_idx == SIZE_MAX) ? 0 : parent_idx;

			// 判断是否为叶子节点
			bool has_children = (entry_pool_idx < entry.json_tree.size() && 
			                     !entry.json_tree[entry_pool_idx].empty());
			node.is_leaf = !has_children;

			if (!has_children) {
				// 叶子节点：pk_value 不需要（叶子没有主键值的概念）
				node.pk_value = 0;
			} else {
				// 非叶子(lca)节点：pk_value 存"业务key"（嵌套主键子字段的值），用于跨层匹配。
				if (entry_pool_idx == 0) {
					node.pk_value = 0;  // 根节点用0占位
					node.has_business_key = true;
				} else {
					field_type_t nested_pk = schema
						? schema->getNestedPk(pool_entry.field_type_index)
						: CollectionSchema::NO_NESTED_PK;
					auto bk = entry.get_lca_business_key(entry_pool_idx, nested_pk);
					node.has_business_key = bk.first;
					node.pk_value = bk.first ? bk.second : 0;
				}

				// 递归构建子节点；ordinal = 同父同字段兄弟中的出现序号，
				// 供无业务键（NO_NESTED_PK）的 GROUPARRAY 做位置式匹配。
				std::unordered_map<field_type_t, uint32_t> child_ordinal;
				for (uint16_t child_pool_idx : entry.json_tree[entry_pool_idx]) {
					size_t child_idx = buildNodeRecursive(entry, schema, child_pool_idx, current_idx);
					field_type_t cfid = nodes[child_idx].field_id;
					nodes[child_idx].ordinal = child_ordinal[cfid]++;
					nodes[current_idx].children.push_back(child_idx);
				}
			}

			return current_idx;
		}

		/**
		 * 计算子树权重（后序遍历）
		 * @return 该子树中叶子节点的数量
		 */
		int computeWeights(size_t node_idx) {
			if (node_idx >= nodes.size()) return 0;
			auto& node = nodes[node_idx];

			if (node.is_leaf) {
				node.weight = 1;
				return 1;
			}

			int total = 0;
			for (size_t child_idx : node.children) {
				total += computeWeights(child_idx);
			}
			node.weight = total;
			return total;
		}

		/**
		 * 向上传播权重减少
		 */
		void propagateWeightUp(size_t node_idx) {
			size_t cur = node_idx;
			while (true) {
				size_t p = nodes[cur].parent;
				if (p == cur) break;  // 到达根节点
				nodes[p].weight--;
				if (nodes[p].weight > 0) break;  // 不需要继续传播
				cur = p;
			}
		}
	};

} // namespace BLEND
