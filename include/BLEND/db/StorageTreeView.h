#pragma once

#include <cstdint>
#include <vector>
#include <cstring>
#include <limits>
#include "BLEND/utils/types.h"
#include "BLEND/utils/utils.h"
#include "BLEND/memory/DocumentEntry.h"
#include "BLEND/memory/DocumentCollectionManager.h"
#include "BLEND/sstable/DocumentSSTableParser.h"
#include "BLEND/file/FileReader.h"

namespace BLEND
{

/**
 * StorageTreeView: 存储层树结构的统一视图
 *
 * 为 UpdateDocument 的归并遍历提供统一的树导航接口。
 * 支持内存层（DocumentEntry）和 SSTable 层的树遍历。
 *
 * 对齐语义（新）：
 * - 叶子节点：仅按 field_id 匹配。
 * - 非叶子(GROUPARRAY/lca)节点：按"业务key"匹配。业务key = 该元素的嵌套主键子字段
 *   (schema.getNestedPk 指定) 的 32 位整型值。匹配命中后，可用 getNodePk 取得该元素
 *   在存储层的对齐 pk(数组下标)，用于把更新版本的 lca pk 对齐到已有元素。
 *
 * 树结构节点索引说明：
 * - MemoryTreeView: 使用 json_field_pool 索引
 * - SSTableTreeView: 使用 DFS 序索引（now_doc_tree_structure / now_doc_metadata 数组下标）
 */
class StorageTreeView {
public:
    virtual ~StorageTreeView() = default;

    /**
     * 在 parent_idx 节点的子节点中查找匹配的子节点。
     * @param parent_idx 父节点索引
     * @param field_id   要查找的字段ID
     * @param match_value 叶子节点无效；非叶子(lca)节点为待匹配的业务key值
     * @return 子节点的索引，-1 表示未找到
     */
    virtual int findChild(size_t parent_idx, field_type_t field_id, uint32_t match_value) = 0;

    /**
     * 位置式查找：返回 parent_idx 下第 ordinal 个 field_id 的非叶子子节点。
     * 仅用于无业务键（NO_NESTED_PK）的 GROUPARRAY：update patch 用数组位置
     * 对齐已有元素，而不是业务键。ordinal 从 0 开始。
     */
    virtual int findChildByIndex(size_t parent_idx, field_type_t field_id, uint32_t ordinal) = 0;

    /**
     * 获取节点的 field_id
     */
    virtual field_type_t getFieldId(size_t node_idx) = 0;

    /**
     * 获取非叶子(lca)节点在存储层的对齐 pk(数组下标)。
     */
    virtual uint32_t getNodePk(size_t node_idx) = 0;

    /**
     * 获取 parent_idx 下、字段为 field_id 的所有非叶子(lca)子节点中最大的对齐 pk。
     * 若无此类子节点，返回 -1。用于为"新增" lca 元素分配追加 pk。
     */
    virtual int64_t getMaxChildPk(size_t parent_idx, field_type_t field_id) = 0;

    /**
     * 该字段配置的嵌套业务键字段；NO_NESTED_PK 表示该 GROUPARRAY 没有业务键，
     * 更新时按位置（ordinal）匹配。
     */
    virtual field_type_t getNestedPk(field_type_t field_id) const = 0;
};

/**
 * MemoryTreeView: 内存层（DocumentEntry）的树视图
 */
class MemoryTreeView : public StorageTreeView {
public:
    MemoryTreeView(const DocumentEntry* entry, const CollectionSchema* schema)
        : entry_(entry), schema_(schema) {}

    int findChild(size_t parent_pool_idx, field_type_t field_id, uint32_t match_value) override {
        if (!entry_ || parent_pool_idx >= entry_->json_tree.size()) return -1;

        const auto& children = entry_->json_tree[parent_pool_idx];
        field_type_t nested_pk = schema_ ? schema_->getNestedPk(field_id)
                                         : CollectionSchema::NO_NESTED_PK;
        for (uint16_t child_pool_idx : children) {
            if (child_pool_idx >= entry_->json_field_pool.size()) continue;
            const auto& tpe = entry_->json_field_pool[child_pool_idx];
            if (tpe.field_type_index != field_id) continue;

            bool is_non_leaf = (child_pool_idx < entry_->json_tree.size() &&
                                !entry_->json_tree[child_pool_idx].empty());
            if (is_non_leaf) {
                // 非叶子(lca)：按业务key匹配
                auto bk = entry_->get_lca_business_key(child_pool_idx, nested_pk);
                if (bk.first && bk.second == match_value) {
                    return static_cast<int>(child_pool_idx);
                }
            } else {
                // 叶子节点：field_id 匹配即可
                return static_cast<int>(child_pool_idx);
            }
        }
        return -1;
    }

    int findChildByIndex(size_t parent_pool_idx, field_type_t field_id,
                         uint32_t ordinal) override {
        if (!entry_ || parent_pool_idx >= entry_->json_tree.size()) return -1;
        uint32_t seen = 0;
        for (uint16_t child_pool_idx : entry_->json_tree[parent_pool_idx]) {
            if (child_pool_idx >= entry_->json_field_pool.size()) continue;
            const auto& tpe = entry_->json_field_pool[child_pool_idx];
            if (tpe.field_type_index != field_id) continue;
            const bool is_non_leaf = (child_pool_idx < entry_->json_tree.size() &&
                                      !entry_->json_tree[child_pool_idx].empty());
            if (!is_non_leaf) continue;
            if (seen == ordinal) return static_cast<int>(child_pool_idx);
            ++seen;
        }
        return -1;
    }

    field_type_t getFieldId(size_t pool_idx) override {
        if (!entry_ || pool_idx >= entry_->json_field_pool.size()) return 0;
        return entry_->json_field_pool[pool_idx].field_type_index;
    }

    uint32_t getNodePk(size_t pool_idx) override {
        if (!entry_ || pool_idx >= entry_->json_field_pool.size()) return 0;
        return static_cast<uint32_t>(entry_->json_field_pool[pool_idx].begin);
    }

    int64_t getMaxChildPk(size_t parent_pool_idx, field_type_t field_id) override {
        if (!entry_ || parent_pool_idx >= entry_->json_tree.size()) return -1;
        int64_t max_pk = -1;
        for (uint16_t child_pool_idx : entry_->json_tree[parent_pool_idx]) {
            if (child_pool_idx >= entry_->json_field_pool.size()) continue;
            const auto& tpe = entry_->json_field_pool[child_pool_idx];
            if (tpe.field_type_index != field_id) continue;
            bool is_non_leaf = (child_pool_idx < entry_->json_tree.size() &&
                                !entry_->json_tree[child_pool_idx].empty());
            if (!is_non_leaf) continue;
            int64_t pk = static_cast<int64_t>(tpe.begin);
            if (pk > max_pk) max_pk = pk;
        }
        return max_pk;
    }

    field_type_t getNestedPk(field_type_t field_id) const override {
        if (!schema_) return CollectionSchema::NO_NESTED_PK;
        return schema_->getNestedPk(field_id);
    }

private:
    const DocumentEntry* entry_;
    const CollectionSchema* schema_;
};

/**
 * SSTableTreeView: SSTable 层的树视图
 *
 * 通过解析 SSTable 中某个文档的三元组列表 (dfs, field_id, second_value) 来导航树结构。
 * dfs (child count) 用于计算子树边界；second_value 对非叶子节点存对齐 pk，对叶子节点存列存位置。
 */
class SSTableTreeView : public StorageTreeView {
public:
    SSTableTreeView(DocumentSSTableParser* parser, doc_id_t doc_id)
        : parser_(parser)
    {
        schema_ = parser ? parser->getSchema() : nullptr;
        auto [off_b, off_e] = parser->getDocOffset(doc_id);
        if (off_b == std::numeric_limits<doc_offset_t>::max()) {
            valid_ = false;
            return;
        }

        static constexpr size_t TRIPLE_SIZE = sizeof(tree_structure_t) +
                                              sizeof(field_type_t) +
                                              sizeof(field_value_pos_in_columnar_data_t);

        size_t triple_count = off_e - off_b;
        size_t byte_offset = off_b * TRIPLE_SIZE;
        size_t byte_size = triple_count * TRIPLE_SIZE;

        std::string raw_data;
        raw_data.resize(byte_size);
        FileReader* reader = parser->getReader();
        if (!reader || !reader->fread(raw_data.data(), byte_size, byte_offset)) {
            valid_ = false;
            return;
        }

        dfs_list_.reserve(triple_count);
        metadata_.reserve(triple_count);

        size_t pos = 0;
        for (size_t i = 0; i < triple_count; i++) {
            tree_structure_t dfs = util::GetDecodeFixed<tree_structure_t>(raw_data.data() + pos);
            pos += sizeof(tree_structure_t);
            field_type_t field_id = util::GetDecodeFixed<field_type_t>(raw_data.data() + pos);
            pos += sizeof(field_type_t);
            field_value_pos_in_columnar_data_t second =
                util::GetDecodeFixed<field_value_pos_in_columnar_data_t>(raw_data.data() + pos);
            pos += sizeof(field_value_pos_in_columnar_data_t);

            dfs_list_.push_back(dfs);
            metadata_.push_back(std::make_pair(field_id, second));
        }

        subtree_end_.resize(triple_count);
        computeSubtreeEnds();

        valid_ = true;
    }

    bool isValid() const { return valid_; }

    int findChild(size_t dfs_idx, field_type_t field_id, uint32_t match_value) override {
        if (!valid_ || dfs_idx >= dfs_list_.size()) return -1;

        size_t dfs = dfs_list_[dfs_idx];
        if (dfs == 0) return -1;

        field_type_t nested_pk = schema_ ? schema_->getNestedPk(field_id)
                                         : CollectionSchema::NO_NESTED_PK;

        size_t child_pos = dfs_idx + 1;
        for (size_t i = 0; i < dfs && child_pos < metadata_.size(); i++) {
            if (metadata_[child_pos].first == field_id) {
                if (dfs_list_[child_pos] > 0) {
                    // 非叶子节点：按业务key匹配
                    auto bk = getSSTableBusinessKey(child_pos, nested_pk);
                    if (bk.first && bk.second == match_value) {
                        return static_cast<int>(child_pos);
                    }
                } else {
                    // 叶子节点：field_id 匹配即可
                    return static_cast<int>(child_pos);
                }
            }
            child_pos = subtree_end_[child_pos];
        }
        return -1;
    }

    int findChildByIndex(size_t dfs_idx, field_type_t field_id, uint32_t ordinal) override {
        if (!valid_ || dfs_idx >= dfs_list_.size()) return -1;
        const size_t dfs = dfs_list_[dfs_idx];
        if (dfs == 0) return -1;
        uint32_t seen = 0;
        size_t child_pos = dfs_idx + 1;
        for (size_t i = 0; i < dfs && child_pos < metadata_.size(); i++) {
            if (metadata_[child_pos].first == field_id && dfs_list_[child_pos] > 0) {
                if (seen == ordinal) return static_cast<int>(child_pos);
                ++seen;
            }
            child_pos = subtree_end_[child_pos];
        }
        return -1;
    }

    field_type_t getFieldId(size_t dfs_idx) override {
        if (!valid_ || dfs_idx >= metadata_.size()) return 0;
        return metadata_[dfs_idx].first;
    }

    uint32_t getNodePk(size_t dfs_idx) override {
        if (!valid_ || dfs_idx >= metadata_.size()) return 0;
        return static_cast<uint32_t>(metadata_[dfs_idx].second);
    }

    int64_t getMaxChildPk(size_t dfs_idx, field_type_t field_id) override {
        if (!valid_ || dfs_idx >= dfs_list_.size()) return -1;
        size_t dfs = dfs_list_[dfs_idx];
        if (dfs == 0) return -1;
        int64_t max_pk = -1;
        size_t child_pos = dfs_idx + 1;
        for (size_t i = 0; i < dfs && child_pos < metadata_.size(); i++) {
            if (metadata_[child_pos].first == field_id && dfs_list_[child_pos] > 0) {
                int64_t pk = static_cast<int64_t>(metadata_[child_pos].second);
                if (pk > max_pk) max_pk = pk;
            }
            child_pos = subtree_end_[child_pos];
        }
        return max_pk;
    }

    field_type_t getNestedPk(field_type_t field_id) const override {
        if (!schema_) return CollectionSchema::NO_NESTED_PK;
        return schema_->getNestedPk(field_id);
    }

    const std::vector<std::pair<field_type_t, field_value_pos_in_columnar_data_t>>& getMetadata() const {
        return metadata_;
    }

    const std::vector<tree_structure_t>& getDFSList() const {
        return dfs_list_;
    }

private:
    DocumentSSTableParser* parser_;
    const CollectionSchema* schema_ = nullptr;
    bool valid_ = false;

    std::vector<tree_structure_t> dfs_list_;
    std::vector<std::pair<field_type_t, field_value_pos_in_columnar_data_t>> metadata_;
    std::vector<size_t> subtree_end_;

    // 读取某个 lca 元素(dfs_idx)的业务key：其嵌套主键子字段(叶子)在列存中的整型值。
    std::pair<bool, uint32_t> getSSTableBusinessKey(size_t lca_dfs_idx, field_type_t nested_pk_field_id) {
        if (nested_pk_field_id == CollectionSchema::NO_NESTED_PK || !parser_) {
            return std::make_pair(false, 0u);
        }
        size_t dfs = dfs_list_[lca_dfs_idx];
        size_t child_pos = lca_dfs_idx + 1;
        for (size_t i = 0; i < dfs && child_pos < metadata_.size(); i++) {
            if (metadata_[child_pos].first == nested_pk_field_id && dfs_list_[child_pos] == 0) {
                field_value_pos_in_columnar_data_t vpos = metadata_[child_pos].second;
                FieldType ft = FieldType::INT64;
                if (schema_ && nested_pk_field_id < schema_->fields.size()) {
                    ft = schema_->fields[nested_pk_field_id].type;
                }
                if (ft == FieldType::INT32) {
                    auto [ok, v] = parser_->getSpecialPositionFieldValue<int32_t>(nested_pk_field_id, vpos, MAXTIME);
                    if (ok) return std::make_pair(true, static_cast<uint32_t>(v));
                } else {
                    auto [ok, v] = parser_->getSpecialPositionFieldValue<int64_t>(nested_pk_field_id, vpos, MAXTIME);
                    if (ok) return std::make_pair(true, static_cast<uint32_t>(v));
                }
                return std::make_pair(false, 0u);
            }
            child_pos = subtree_end_[child_pos];
        }
        return std::make_pair(false, 0u);
    }

    void computeSubtreeEnds() {
        size_t n = dfs_list_.size();
        if (n == 0) return;
        computeSubtreeEndRecursive(0);
    }

    size_t computeSubtreeEndRecursive(size_t idx) {
        size_t end = idx + 1;
        size_t dfs = dfs_list_[idx];
        size_t child_pos = idx + 1;

        for (size_t i = 0; i < dfs && child_pos < dfs_list_.size(); i++) {
            size_t child_end = computeSubtreeEndRecursive(child_pos);
            end = child_end;
            child_pos = child_end;
        }

        subtree_end_[idx] = end;
        return end;
    }
};

} // namespace BLEND
