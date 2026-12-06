#include "blackbox/storage/iceberg/manifest.hpp"

#include "avro.hpp"
#include "json.hpp"

namespace blackbox::storage::iceberg {

using detail::AvroDecoder;
using detail::AvroEncoder;

namespace {

// Avro schemas, field ids from the Iceberg spec (v2). The writer embeds them verbatim and the
// reader accepts exactly these (files written by other engines need schema resolution, which
// is out of scope).
std::string int_map_field(const char* name, int field_id, int key_id, int value_id, const char* value_type) {
    const std::string record = "k" + std::to_string(key_id) + "_v" + std::to_string(value_id);
    return std::string(R"({"name":")") + name + R"(","type":["null",{"type":"array","items":{"type":"record","name":")" +
           record + R"(","fields":[{"name":"key","type":"int","field-id":)" + std::to_string(key_id) +
           R"(},{"name":"value","type":")" + value_type + R"(","field-id":)" + std::to_string(value_id) +
           R"(}]},"logicalType":"map"}],"default":null,"field-id":)" + std::to_string(field_id) + "}";
}

const std::string& manifest_entry_schema() {
    static const std::string kSchema =
        std::string(R"({"type":"record","name":"manifest_entry","fields":[)") +
        R"({"name":"status","type":"int","field-id":0},)" +
        R"({"name":"snapshot_id","type":["null","long"],"default":null,"field-id":1},)" +
        R"({"name":"sequence_number","type":["null","long"],"default":null,"field-id":3},)" +
        R"({"name":"file_sequence_number","type":["null","long"],"default":null,"field-id":4},)" +
        R"({"name":"data_file","type":{"type":"record","name":"r2","fields":[)" +
        R"({"name":"content","type":"int","field-id":134},)" +
        R"({"name":"file_path","type":"string","field-id":100},)" +
        R"({"name":"file_format","type":"string","field-id":101},)" +
        R"({"name":"partition","type":{"type":"record","name":"r102","fields":[]},"field-id":102},)" +
        R"({"name":"record_count","type":"long","field-id":103},)" +
        R"({"name":"file_size_in_bytes","type":"long","field-id":104},)" +
        int_map_field("column_sizes", 108, 117, 118, "long") + "," +
        int_map_field("value_counts", 109, 119, 120, "long") + "," +
        int_map_field("null_value_counts", 110, 121, 122, "long") + "," +
        int_map_field("nan_value_counts", 137, 138, 139, "long") + "," +
        int_map_field("lower_bounds", 125, 126, 127, "bytes") + "," +
        int_map_field("upper_bounds", 128, 129, 130, "bytes") + "," +
        R"({"name":"key_metadata","type":["null","bytes"],"default":null,"field-id":131},)" +
        R"({"name":"split_offsets","type":["null",{"type":"array","items":"long","element-id":133}],"default":null,"field-id":132},)" +
        R"({"name":"equality_ids","type":["null",{"type":"array","items":"int","element-id":136}],"default":null,"field-id":135},)" +
        R"({"name":"sort_order_id","type":["null","int"],"default":null,"field-id":140})" +
        R"(]},"field-id":2}]})";
    return kSchema;
}

const std::string& manifest_file_schema() {
    static const std::string kSchema =
        std::string(R"({"type":"record","name":"manifest_file","fields":[)") +
        R"({"name":"manifest_path","type":"string","field-id":500},)" +
        R"({"name":"manifest_length","type":"long","field-id":501},)" +
        R"({"name":"partition_spec_id","type":"int","field-id":502},)" +
        R"({"name":"content","type":"int","field-id":517},)" +
        R"({"name":"sequence_number","type":"long","field-id":515},)" +
        R"({"name":"min_sequence_number","type":"long","field-id":516},)" +
        R"({"name":"added_snapshot_id","type":"long","field-id":503},)" +
        R"({"name":"added_files_count","type":"int","field-id":504},)" +
        R"({"name":"existing_files_count","type":"int","field-id":505},)" +
        R"({"name":"deleted_files_count","type":"int","field-id":506},)" +
        R"({"name":"added_rows_count","type":"long","field-id":512},)" +
        R"({"name":"existing_rows_count","type":"long","field-id":513},)" +
        R"({"name":"deleted_rows_count","type":"long","field-id":514},)" +
        R"({"name":"partitions","type":["null",{"type":"array","items":{"type":"record","name":"r508","fields":[)" +
        R"({"name":"contains_null","type":"boolean","field-id":509},)" +
        R"({"name":"contains_nan","type":["null","boolean"],"default":null,"field-id":518},)" +
        R"({"name":"lower_bound","type":["null","bytes"],"default":null,"field-id":510},)" +
        R"({"name":"upper_bound","type":["null","bytes"],"default":null,"field-id":511}]},"element-id":508}],"default":null,"field-id":507},)" +
        R"({"name":"key_metadata","type":["null","bytes"],"default":null,"field-id":519}]})";
    return kSchema;
}

void write_optional_long(AvroEncoder& enc, const std::optional<std::int64_t>& value) {
    if (value) {
        enc.write_union(1);
        enc.write_long(*value);
    } else {
        enc.write_union(0);
    }
}

template <typename V, typename Write>
void write_int_map(AvroEncoder& enc, const std::map<std::int32_t, V>& map, Write write_value) {
    if (map.empty()) {
        enc.write_union(0);
        return;
    }
    enc.write_union(1);
    enc.write_long(static_cast<std::int64_t>(map.size()));
    for (const auto& [key, value] : map) {
        enc.write_int(key);
        write_value(value);
    }
    enc.write_long(0);
}

std::optional<std::int64_t> read_optional_long(AvroDecoder& dec) {
    if (dec.read_union(2) == 0) {
        return std::nullopt;
    }
    return dec.read_long();
}

template <typename V, typename Read>
void read_int_map(AvroDecoder& dec, std::map<std::int32_t, V>& map, Read read_value) {
    if (dec.read_union(2) == 0) {
        return;
    }
    for (std::int64_t n = dec.read_block(); n > 0 && dec.ok(); n = dec.read_block()) {
        for (std::int64_t i = 0; i < n && dec.ok(); ++i) {
            const std::int32_t key = dec.read_int();
            V value = read_value();
            if (!map.emplace(key, std::move(value)).second) {
                dec.fail();  // duplicate key
            }
        }
    }
}

/// Skips an optional array of a primitive (split_offsets / equality_ids) or a null.
void skip_optional_array(AvroDecoder& dec) {
    if (dec.read_union(2) == 0) {
        return;
    }
    for (std::int64_t n = dec.read_block(); n > 0 && dec.ok(); n = dec.read_block()) {
        for (std::int64_t i = 0; i < n && dec.ok(); ++i) {
            static_cast<void>(dec.read_long());
        }
    }
}

std::string schema_metadata(const IcebergSchema& schema) {
    detail::Json fields = detail::Json::array();
    for (const SchemaField& field : schema.fields) {
        fields.push(detail::Json::object()
                        .set("id", field.id)
                        .set("name", field.name)
                        .set("required", field.required)
                        .set("type", to_string(field.type)));
    }
    return detail::Json::object()
        .set("type", "struct")
        .set("schema-id", schema.schema_id)
        .set("fields", std::move(fields))
        .dump(false);
}

}  // namespace

std::vector<std::byte> bound_of(std::int32_t value) {
    std::vector<std::byte> out(4);
    for (std::size_t i = 0; i < 4; ++i) {
        out[i] = static_cast<std::byte>((static_cast<std::uint32_t>(value) >> (8 * i)) & 0xFFu);
    }
    return out;
}

std::vector<std::byte> bound_of(std::int64_t value) {
    std::vector<std::byte> out(8);
    for (std::size_t i = 0; i < 8; ++i) {
        out[i] = static_cast<std::byte>((static_cast<std::uint64_t>(value) >> (8 * i)) & 0xFFu);
    }
    return out;
}

// ----------------------------------------------------------------------------------------------
// Manifests
// ----------------------------------------------------------------------------------------------

void encode_manifest(const IcebergSchema& schema, std::span<const ManifestEntry> entries, std::vector<std::byte>& out) {
    std::vector<std::byte> data;
    AvroEncoder enc(data);
    for (const ManifestEntry& entry : entries) {
        enc.write_int(static_cast<std::int32_t>(entry.status));
        write_optional_long(enc, entry.snapshot_id);
        write_optional_long(enc, entry.sequence_number);
        write_optional_long(enc, entry.file_sequence_number);
        const DataFile& file = entry.file;
        enc.write_int(0);  // content: data
        enc.write_string(file.path);
        enc.write_string(file.format);
        // partition: empty record (unpartitioned), no bytes
        enc.write_long(file.record_count);
        enc.write_long(file.file_size_in_bytes);
        enc.write_union(0);  // column_sizes
        write_int_map(enc, file.value_counts, [&](std::int64_t v) { enc.write_long(v); });
        write_int_map(enc, file.null_value_counts, [&](std::int64_t v) { enc.write_long(v); });
        enc.write_union(0);  // nan_value_counts
        write_int_map(enc, file.lower_bounds, [&](const std::vector<std::byte>& v) { enc.write_bytes(v); });
        write_int_map(enc, file.upper_bounds, [&](const std::vector<std::byte>& v) { enc.write_bytes(v); });
        enc.write_union(0);  // key_metadata
        enc.write_union(0);  // split_offsets
        enc.write_union(0);  // equality_ids
        enc.write_union(0);  // sort_order_id
    }
    const std::vector<std::pair<std::string, std::string>> metadata = {
        {"schema", schema_metadata(schema)},
        {"schema-id", std::to_string(schema.schema_id)},
        {"partition-spec", "[]"},
        {"partition-spec-id", "0"},
        {"format-version", "2"},
        {"content", "data"},
    };
    detail::write_avro_file(manifest_entry_schema(), metadata, data, static_cast<std::int64_t>(entries.size()), out);
}

std::error_code decode_manifest(std::span<const std::byte> file, std::vector<ManifestEntry>& out,
                                const ManifestFile* owner) {
    detail::AvroFile avro;
    if (!detail::read_avro_file(file, avro)) {
        return StorageErrc::iceberg_corrupt;
    }
    if (avro.schema != manifest_entry_schema()) {
        return StorageErrc::unsupported_format;
    }
    const std::string* content = avro.value("content");
    if (content != nullptr && *content != "data") {
        return StorageErrc::unsupported_format;  // delete manifests
    }
    AvroDecoder dec(avro.data);
    std::vector<ManifestEntry> entries;
    for (std::int64_t i = 0; i < avro.count && dec.ok(); ++i) {
        ManifestEntry entry;
        const std::int32_t status = dec.read_int();
        if (status < 0 || status > 2) {
            dec.fail();
        }
        entry.status = static_cast<EntryStatus>(status);
        entry.snapshot_id = read_optional_long(dec);
        entry.sequence_number = read_optional_long(dec);
        entry.file_sequence_number = read_optional_long(dec);
        DataFile& f = entry.file;
        if (dec.read_int() != 0) {
            dec.fail();  // position / equality delete files
        }
        f.path = dec.read_string();
        f.format = dec.read_string();
        f.record_count = dec.read_long();
        f.file_size_in_bytes = dec.read_long();
        std::map<std::int32_t, std::int64_t> ignored;
        read_int_map(dec, ignored, [&] { return dec.read_long(); });  // column_sizes
        read_int_map(dec, f.value_counts, [&] { return dec.read_long(); });
        read_int_map(dec, f.null_value_counts, [&] { return dec.read_long(); });
        read_int_map(dec, ignored, [&] { return dec.read_long(); });  // nan_value_counts
        read_int_map(dec, f.lower_bounds, [&] { return dec.read_bytes(); });
        read_int_map(dec, f.upper_bounds, [&] { return dec.read_bytes(); });
        if (dec.read_union(2) == 1) {
            static_cast<void>(dec.read_bytes());  // key_metadata
        }
        skip_optional_array(dec);  // split_offsets
        skip_optional_array(dec);  // equality_ids
        if (dec.read_union(2) == 1) {
            static_cast<void>(dec.read_int());  // sort_order_id
        }
        if (!dec.ok() || f.path.empty() || f.record_count < 0 || f.file_size_in_bytes < 0) {
            return StorageErrc::iceberg_corrupt;
        }
        if (owner != nullptr && entry.status == EntryStatus::added) {
            if (!entry.snapshot_id) {
                entry.snapshot_id = owner->added_snapshot_id;
            }
            if (!entry.sequence_number) {
                entry.sequence_number = owner->sequence_number;
            }
            if (!entry.file_sequence_number) {
                entry.file_sequence_number = owner->sequence_number;
            }
        }
        entries.push_back(std::move(entry));
    }
    if (!dec.ok() || !dec.at_end()) {
        return StorageErrc::iceberg_corrupt;
    }
    out = std::move(entries);
    return {};
}

// ----------------------------------------------------------------------------------------------
// Manifest lists
// ----------------------------------------------------------------------------------------------

void encode_manifest_list(std::int64_t snapshot_id, std::optional<std::int64_t> parent_snapshot_id,
                          std::int64_t sequence_number, std::span<const ManifestFile> manifests,
                          std::vector<std::byte>& out) {
    std::vector<std::byte> data;
    AvroEncoder enc(data);
    for (const ManifestFile& m : manifests) {
        enc.write_string(m.path);
        enc.write_long(m.length);
        enc.write_int(m.partition_spec_id);
        enc.write_int(0);  // content: data
        enc.write_long(m.sequence_number);
        enc.write_long(m.min_sequence_number);
        enc.write_long(m.added_snapshot_id);
        enc.write_int(m.added_files_count);
        enc.write_int(m.existing_files_count);
        enc.write_int(m.deleted_files_count);
        enc.write_long(m.added_rows_count);
        enc.write_long(m.existing_rows_count);
        enc.write_long(m.deleted_rows_count);
        enc.write_union(1);  // partitions: empty array (unpartitioned)
        enc.write_long(0);
        enc.write_union(0);  // key_metadata
    }
    const std::vector<std::pair<std::string, std::string>> metadata = {
        {"snapshot-id", std::to_string(snapshot_id)},
        {"parent-snapshot-id", parent_snapshot_id ? std::to_string(*parent_snapshot_id) : "null"},
        {"sequence-number", std::to_string(sequence_number)},
        {"format-version", "2"},
    };
    detail::write_avro_file(manifest_file_schema(), metadata, data, static_cast<std::int64_t>(manifests.size()), out);
}

std::error_code decode_manifest_list(std::span<const std::byte> file, std::vector<ManifestFile>& out) {
    detail::AvroFile avro;
    if (!detail::read_avro_file(file, avro)) {
        return StorageErrc::iceberg_corrupt;
    }
    if (avro.schema != manifest_file_schema()) {
        return StorageErrc::unsupported_format;
    }
    AvroDecoder dec(avro.data);
    std::vector<ManifestFile> manifests;
    for (std::int64_t i = 0; i < avro.count && dec.ok(); ++i) {
        ManifestFile m;
        m.path = dec.read_string();
        m.length = dec.read_long();
        m.partition_spec_id = dec.read_int();
        if (dec.read_int() != 0) {
            dec.fail();  // delete manifests
        }
        m.sequence_number = dec.read_long();
        m.min_sequence_number = dec.read_long();
        m.added_snapshot_id = dec.read_long();
        m.added_files_count = dec.read_int();
        m.existing_files_count = dec.read_int();
        m.deleted_files_count = dec.read_int();
        m.added_rows_count = dec.read_long();
        m.existing_rows_count = dec.read_long();
        m.deleted_rows_count = dec.read_long();
        if (dec.read_union(2) == 1) {
            for (std::int64_t n = dec.read_block(); n > 0 && dec.ok(); n = dec.read_block()) {
                for (std::int64_t k = 0; k < n && dec.ok(); ++k) {
                    static_cast<void>(dec.read_bool());
                    if (dec.read_union(2) == 1) {
                        static_cast<void>(dec.read_bool());
                    }
                    for (int b = 0; b < 2; ++b) {
                        if (dec.read_union(2) == 1) {
                            static_cast<void>(dec.read_bytes());
                        }
                    }
                }
            }
        }
        if (dec.read_union(2) == 1) {
            static_cast<void>(dec.read_bytes());
        }
        if (!dec.ok() || m.path.empty() || m.length < 0 || m.min_sequence_number > m.sequence_number) {
            return StorageErrc::iceberg_corrupt;
        }
        manifests.push_back(std::move(m));
    }
    if (!dec.ok() || !dec.at_end()) {
        return StorageErrc::iceberg_corrupt;
    }
    out = std::move(manifests);
    return {};
}

}  // namespace blackbox::storage::iceberg
