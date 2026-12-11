// Auto-generated schema for customer_orders
// Generated from: warehouse_1.json
// Total fields: 74

#pragma once
#include "BLEND/memory/DocumentCollectionManager.h"
#include "BLEND/utils/types.h"
#include <string>
#include <vector>
#include <unordered_map>

namespace BLEND {

inline CollectionSchema create_customer_orders_schema() {
    CollectionSchema schema;

    // 74 fields
    schema.fields.push_back({"c_id", BLEND::FieldType::INT64, true, false});
    schema.fields.push_back({"c_discount", BLEND::FieldType::DOUBLE, false, true});
    schema.fields.push_back({"c_credit", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_credit_lim", BLEND::FieldType::DOUBLE, false, true});
    schema.fields.push_back({"c_balance", BLEND::FieldType::DOUBLE, false, true});
    schema.fields.push_back({"c_ytd_payment", BLEND::FieldType::DOUBLE, false, true});
    schema.fields.push_back({"c_payment_cnt", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"c_delivery_cnt", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"c_since", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_data", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_name_first", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_name_middle", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_name_last", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_addresses", BLEND::FieldType::GROUPARRAY, false, true});
    schema.fields.push_back({"c_addresses.c_address_id", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"c_addresses.c_address_kind", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_addresses.c_street_1", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_addresses.c_street_2", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_addresses.c_city", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_addresses.c_state", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_addresses.c_zip", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_phones", BLEND::FieldType::GROUPARRAY, false, true});
    schema.fields.push_back({"c_phones.c_phone_id", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"c_phones.c_phone_kind", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_phones.c_phone_number", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_item_categories", BLEND::FieldType::GROUPARRAY, false, true});
    schema.fields.push_back({"c_item_categories.c_item_categorie_id", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"c_item_categories.c_item_categorie", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_extra_001", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_extra_002", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_extra_003", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_extra_004", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_extra_005", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_extra_006", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_extra_007", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_extra_008", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_extra_009", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_extra_010", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_extra_011", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_extra_012", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_extra_013", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_extra_014", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_extra_015", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_extra_016", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders", BLEND::FieldType::GROUPARRAY, false, true});
    schema.fields.push_back({"c_orders.o_id", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"c_orders.o_carrier_id", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"c_orders.o_ol_cnt", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"c_orders.o_all_local", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"c_orders.o_entry_d", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_extra_001", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_extra_002", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_extra_003", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_extra_004", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_extra_005", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_extra_006", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_extra_007", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_extra_008", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_extra_009", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_extra_010", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_extra_011", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_extra_012", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_extra_013", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_extra_014", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_extra_015", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_extra_016", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_orderline", BLEND::FieldType::GROUPARRAY, false, true});
    schema.fields.push_back({"c_orders.o_orderline.ol_number", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"c_orders.o_orderline.ol_i_id", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"c_orders.o_orderline.ol_supply_w_id", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"c_orders.o_orderline.ol_quantity", BLEND::FieldType::INT64, false, true});
    schema.fields.push_back({"c_orders.o_orderline.ol_amount", BLEND::FieldType::DOUBLE, false, true});
    schema.fields.push_back({"c_orders.o_orderline.ol_dist_info", BLEND::FieldType::STRING, false, true});
    schema.fields.push_back({"c_orders.o_orderline.ol_delivery_d", BLEND::FieldType::STRING, false, true});

    schema.primary_key_fields = {{"c_id"}};

    schema.field_index["c_id"] = 0;
    schema.field_index["c_discount"] = 1;
    schema.field_index["c_credit"] = 2;
    schema.field_index["c_credit_lim"] = 3;
    schema.field_index["c_balance"] = 4;
    schema.field_index["c_ytd_payment"] = 5;
    schema.field_index["c_payment_cnt"] = 6;
    schema.field_index["c_delivery_cnt"] = 7;
    schema.field_index["c_since"] = 8;
    schema.field_index["c_data"] = 9;
    schema.field_index["c_name_first"] = 10;
    schema.field_index["c_name_middle"] = 11;
    schema.field_index["c_name_last"] = 12;
    schema.field_index["c_addresses"] = 13;
    schema.field_index["c_addresses.c_address_id"] = 14;
    schema.field_index["c_addresses.c_address_kind"] = 15;
    schema.field_index["c_addresses.c_street_1"] = 16;
    schema.field_index["c_addresses.c_street_2"] = 17;
    schema.field_index["c_addresses.c_city"] = 18;
    schema.field_index["c_addresses.c_state"] = 19;
    schema.field_index["c_addresses.c_zip"] = 20;
    schema.field_index["c_phones"] = 21;
    schema.field_index["c_phones.c_phone_id"] = 22;
    schema.field_index["c_phones.c_phone_kind"] = 23;
    schema.field_index["c_phones.c_phone_number"] = 24;
    schema.field_index["c_item_categories"] = 25;
    schema.field_index["c_item_categories.c_item_categorie_id"] = 26;
    schema.field_index["c_item_categories.c_item_categorie"] = 27;
    schema.field_index["c_extra_001"] = 28;
    schema.field_index["c_extra_002"] = 29;
    schema.field_index["c_extra_003"] = 30;
    schema.field_index["c_extra_004"] = 31;
    schema.field_index["c_extra_005"] = 32;
    schema.field_index["c_extra_006"] = 33;
    schema.field_index["c_extra_007"] = 34;
    schema.field_index["c_extra_008"] = 35;
    schema.field_index["c_extra_009"] = 36;
    schema.field_index["c_extra_010"] = 37;
    schema.field_index["c_extra_011"] = 38;
    schema.field_index["c_extra_012"] = 39;
    schema.field_index["c_extra_013"] = 40;
    schema.field_index["c_extra_014"] = 41;
    schema.field_index["c_extra_015"] = 42;
    schema.field_index["c_extra_016"] = 43;
    schema.field_index["c_orders"] = 44;
    schema.field_index["c_orders.o_id"] = 45;
    schema.field_index["c_orders.o_carrier_id"] = 46;
    schema.field_index["c_orders.o_ol_cnt"] = 47;
    schema.field_index["c_orders.o_all_local"] = 48;
    schema.field_index["c_orders.o_entry_d"] = 49;
    schema.field_index["c_orders.o_extra_001"] = 50;
    schema.field_index["c_orders.o_extra_002"] = 51;
    schema.field_index["c_orders.o_extra_003"] = 52;
    schema.field_index["c_orders.o_extra_004"] = 53;
    schema.field_index["c_orders.o_extra_005"] = 54;
    schema.field_index["c_orders.o_extra_006"] = 55;
    schema.field_index["c_orders.o_extra_007"] = 56;
    schema.field_index["c_orders.o_extra_008"] = 57;
    schema.field_index["c_orders.o_extra_009"] = 58;
    schema.field_index["c_orders.o_extra_010"] = 59;
    schema.field_index["c_orders.o_extra_011"] = 60;
    schema.field_index["c_orders.o_extra_012"] = 61;
    schema.field_index["c_orders.o_extra_013"] = 62;
    schema.field_index["c_orders.o_extra_014"] = 63;
    schema.field_index["c_orders.o_extra_015"] = 64;
    schema.field_index["c_orders.o_extra_016"] = 65;
    schema.field_index["c_orders.o_orderline"] = 66;
    schema.field_index["c_orders.o_orderline.ol_number"] = 67;
    schema.field_index["c_orders.o_orderline.ol_i_id"] = 68;
    schema.field_index["c_orders.o_orderline.ol_supply_w_id"] = 69;
    schema.field_index["c_orders.o_orderline.ol_quantity"] = 70;
    schema.field_index["c_orders.o_orderline.ol_amount"] = 71;
    schema.field_index["c_orders.o_orderline.ol_dist_info"] = 72;
    schema.field_index["c_orders.o_orderline.ol_delivery_d"] = 73;

    schema.pre = {
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        13,
        13,
        13,
        13,
        13,
        13,
        13,
        SIZE_MAX,
        21,
        21,
        21,
        SIZE_MAX,
        25,
        25,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        SIZE_MAX,
        44,
        44,
        44,
        44,
        44,
        44,
        44,
        44,
        44,
        44,
        44,
        44,
        44,
        44,
        44,
        44,
        44,
        44,
        44,
        44,
        44,
        44,
        66,
        66,
        66,
        66,
        66,
        66,
        66
    };
    schema.high = {
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        2,
        2,
        2,
        2,
        2,
        2,
        2,
        1,
        2,
        2,
        2,
        1,
        2,
        2,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        1,
        2,
        2,
        2,
        2,
        2,
        2,
        2,
        2,
        2,
        2,
        2,
        2,
        2,
        2,
        2,
        2,
        2,
        2,
        2,
        2,
        2,
        2,
        3,
        3,
        3,
        3,
        3,
        3,
        3
    };
    schema.is_leaf = {
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        false,
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        false,
        true,
        true,
        true,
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
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        true,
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
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        true,
        false,
        true,
        true,
        true,
        true,
        true,
        true,
        true
    };
    schema.is_update_field = std::vector<bool>(74, true);

    // 由 pre[] 树结构计算任意 (x,y) 的 LCA field_id，填充 lca_map（供 getLCA 使用）
    schema.build_lca_map();

    // 为每个 GROUPARRAY 字段推导嵌套主键子字段（业务key来源），供更新对齐使用
    schema.build_nested_pk_field();

    return schema;
}

} // namespace BLEND
