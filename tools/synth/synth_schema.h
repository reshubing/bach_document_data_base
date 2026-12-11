// Auto-generated schema for customer_orders
// Generated from: sample.json
// Total fields: 12

#pragma once
#include "BLEND/memory/DocumentCollectionManager.h"
#include "BLEND/utils/types.h"
#include <string>
#include <vector>
#include <unordered_map>

namespace BLEND {

inline CollectionSchema create_synth_schema() {
    CollectionSchema schema;

    // 12 fields
    schema.fields.push_back({"a", BLEND::FieldType::GROUPARRAY, false, true});
    schema.fields.push_back({"a.b", BLEND::FieldType::GROUPARRAY, false, true});
    schema.fields.push_back({"a.b.c1", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"a.b.c2", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"a.b.c3", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"a.b.c4", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"a.b.c5", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"a.b.c6", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"a.b.c7", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"a.b.c8", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"a.b.c9", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"a.b.c10", BLEND::FieldType::INT64, false, true});

    // Keyless synthetic schema: document identity is the internal doc_id assigned
    // in insertion order (the data has no business-key field).
    schema.primary_key_fields = {};

    schema.field_index["a"] = 0;
    schema.field_index["a.b"] = 1;
    schema.field_index["a.b.c1"] = 2;
    schema.field_index["a.b.c2"] = 3;
    schema.field_index["a.b.c3"] = 4;
    schema.field_index["a.b.c4"] = 5;
    schema.field_index["a.b.c5"] = 6;
    schema.field_index["a.b.c6"] = 7;
    schema.field_index["a.b.c7"] = 8;
    schema.field_index["a.b.c8"] = 9;
    schema.field_index["a.b.c9"] = 10;
    schema.field_index["a.b.c10"] = 11;

    schema.pre = {
        SIZE_MAX,
        0,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1
    };
    schema.high = {
        1,
        2,
        3,
        3,
        3,
        3,
        3,
        3,
        3,
        3,
        3,
        3
    };
    schema.is_leaf = {
        false,
        false,
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        true
    };
    schema.is_update_field = std::vector<bool>(12, true);

    // 由 pre[] 树结构计算任意 (x,y) 的 LCA field_id，填充 lca_map（供 getLCA 使用）
    schema.build_lca_map();

    // 为每个 GROUPARRAY 字段推导嵌套主键子字段（业务key来源），供更新对齐使用
    schema.build_nested_pk_field();

    // The synthetic schema has no business-key field: a and b are updated by
    // array position (UpdateDocumentAtPath), so disable business-key matching.
    schema.nested_pk_field.assign(schema.fields.size(), CollectionSchema::NO_NESTED_PK);

    return schema;
}

} // namespace BLEND
