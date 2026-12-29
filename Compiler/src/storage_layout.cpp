#include <ryo/compiler/storage_layout.hpp>

#include <algorithm>
#include <limits>
#include <unordered_set>

namespace ryo::compiler {

std::optional<StorageLayout> storage_layout(const HIRTypeTable &types, TypeId type)
{
    std::unordered_set<TypeId> active;
    const auto align
        = [](std::uint64_t size, std::uint64_t alignment) -> std::optional<std::uint64_t> {
        const auto padding = (alignment - size % alignment) % alignment;
        if (size > std::numeric_limits<std::uint64_t>::max() - padding)
            return std::nullopt;
        return size + padding;
    };
    const auto visit = [&](TypeId id, const auto &self) -> std::optional<StorageLayout> {
        if (id >= types.records.size() || !active.insert(id).second)
            return std::nullopt;
        struct Leave {
            std::unordered_set<TypeId> &active;
            TypeId id;
            ~Leave() { active.erase(id); }
        } leave { active, id };
        const auto &record = types.records[id];
        if (record.kind == HIRType::Kind::Void
            || (record.kind == HIRType::Kind::Named
                && record.declaration_kind == TypeDecl::Kind::Unknown))
            return std::nullopt;
        if (record.parameter != 0 || record.effect_declaration != 0)
            return std::nullopt;
        const auto apply_declared = [&](StorageLayout result) -> StorageLayout {
            if (record.declared_alignment)
                result.alignment = std::max(result.alignment, *record.declared_alignment);
            if (result.size != 0) {
                if (const auto rounded = align(result.size, result.alignment))
                    result.size = *rounded;
            }
            result.array_stride = result.size;
            return result;
        };
        if (record.kind == HIRType::Kind::Pointer || record.kind == HIRType::Kind::CFunction)
            return apply_declared({ 8, 8 });
        if (record.kind == HIRType::Kind::Function || record.kind == HIRType::Kind::Slice)
            return apply_declared({ 16, 8 });
        if (record.kind == HIRType::Kind::Array) {
            if (!record.array_length || record.arguments.size() != 1)
                return std::nullopt;
            const auto count = concrete_integer(*record.array_length);
            const auto element = self(record.arguments[0].type_id(), self);
            if (!count || count->is_negative() || !count->fits_unsigned(64) || !element)
                return std::nullopt;
            const auto size = *count * *BigInt::parse(std::to_string(element->size));
            if (!size.fits_unsigned(64))
                return std::nullopt;
            auto result = apply_declared({ size.words(64).front(), element->alignment });
            result.array_stride = element->size;
            return result;
        }
        if (record.layout) {
            const auto &layout = *record.layout;
            if (layout.pointer_sized)
                return apply_declared({ 8, 8 });
            if (layout.scalar_boolean)
                return apply_declared({ 1, 1 });
            if (layout.scalar_bits) {
                const auto bytes = (*layout.scalar_bits + 7) / 8;
                return apply_declared({ bytes, bytes });
            }
        }
        if (record.underlying) {
            auto result = self(*record.underlying, self);
            if (result)
                *result = apply_declared(*result);
            return result;
        }
        if (!record.definition_complete && record.kind != HIRType::Kind::Tuple)
            return std::nullopt;
        if (record.is_record() || record.kind == HIRType::Kind::Tuple) {
            StorageLayout result;
            const auto count = record.kind == HIRType::Kind::Tuple ? record.arguments.size()
                                                                   : record.fields.size();
            for (std::size_t i = 0; i < count; ++i) {
                const auto layout
                    = self(record.kind == HIRType::Kind::Tuple ? record.arguments[i].type_id()
                                                               : record.fields[i].type,
                        self);
                if (!layout)
                    return std::nullopt;
                auto field_alignment
                    = record.kind == HIRType::Kind::Named && record.fields[i].declared_alignment
                    ? *record.fields[i].declared_alignment
                    : layout->alignment;
                if (record.is_newtype() && count == 1)
                    field_alignment = std::max({ layout->alignment, field_alignment,
                        record.declared_alignment.value_or(1) });
                const auto offset = align(result.size, field_alignment);
                if (!offset || *offset > std::numeric_limits<std::uint64_t>::max() - layout->size)
                    return std::nullopt;
                result.field_offsets.push_back(*offset);
                result.field_alignments.push_back(field_alignment);
                result.size = *offset + layout->size;
                result.alignment = std::max(result.alignment, field_alignment);
            }
            const auto size = align(result.size, result.alignment);
            if (!size)
                return std::nullopt;
            result.size = *size;
            return apply_declared(result);
        }
        if (record.declaration_kind == TypeDecl::Kind::Enum) {
            if (record.enum_underlying) {
                auto result = self(*record.enum_underlying, self);
                if (result)
                    *result = apply_declared(*result);
                return result;
            }
            StorageLayout payload { 1, 1 };
            for (const auto &variant : record.variants) {
                if (!variant.payload)
                    continue;
                const auto layout = self(*variant.payload, self);
                if (!layout)
                    return std::nullopt;
                payload.size = std::max(payload.size, layout->size);
                payload.alignment = std::max(payload.alignment, layout->alignment);
            }
            const auto payload_size = align(payload.size, payload.alignment);
            const auto offset = align(4, payload.alignment);
            if (!payload_size || !offset
                || *offset > std::numeric_limits<std::uint64_t>::max() - *payload_size)
                return std::nullopt;
            const auto alignment = std::max(std::uint64_t { 4 }, payload.alignment);
            const auto size = align(*offset + *payload_size, alignment);
            if (!size)
                return std::nullopt;
            auto result = apply_declared({ *size, alignment });
            result.enum_tag_offset = 0;
            result.enum_payload_offset = *offset;
            return result;
        }
        return std::nullopt;
    };
    return visit(type, visit);
}

}
