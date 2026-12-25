// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include <shader/spirv_recompiler.h>
#include <shader/usse_constant_table.h>
#include <shader/usse_program_analyzer.h>
#include <shader/usse_utilities.h>

#include <util/float_to_half.h>
#include <util/log.h>

#include <SPIRV/GLSL.std.450.h>
#include <features/state.h>

#include <bitset>

namespace shader::usse::utils {

static spv::Id get_correspond_constant_with_channel(spv::Builder &b, shader::usse::SwizzleChannel swizz) {
    switch (swizz) {
    case shader::usse::SwizzleChannel::C_0: {
        return b.makeFloatConstant(0.0f);
    }

    case shader::usse::SwizzleChannel::C_1: {
        return b.makeFloatConstant(1.0f);
    }

    case shader::usse::SwizzleChannel::C_2: {
        return b.makeFloatConstant(2.0f);
    }

    case shader::usse::SwizzleChannel::C_H: {
        return b.makeFloatConstant(0.5f);
    }

    default:
        break;
    }

    return spv::NoResult;
}

spv::Id finalize(spv::Builder &b, spv::Id first, spv::Id second, const Swizzle4 swizz, spv::Id offset, const Imm4 dest_mask) {
    if (first == spv::NoResult || second == spv::NoResult) {
        return spv::NoResult;
    }

    std::vector<spv::Id> ops;

    spv::Id target_type = utils::unwrap_type(b, b.getTypeId(first));

    const auto first_comp_count = b.getNumComponents(first);

    const bool offset_is_const = b.isConstant(offset);
    const int offset_value = offset_is_const ? b.getConstantScalar(offset) : 0;
    if (offset_is_const && (offset_value % 4 == 0) && is_default(swizz, 4) && dest_mask == 0b1111 && b.getNumComponents(first) == 4) {
        return first;
    }

    const spv::Id i32 = b.makeIntType(32);
    // if offset is not constant, threshold to be considered in the first base
    spv::Id first_base_threshold = 0;
    if (!offset_is_const) {
        // threshold is 4 - offset % 4
        spv::Id off_mod_4 = b.createBinOp(spv::OpBitwiseAnd, i32, offset, b.makeIntConstant(3));
        first_base_threshold = b.createBinOp(spv::OpISub, i32, b.makeIntConstant(4), off_mod_4);
    }

    // Try to plant a composite construct
    for (auto i = 0; i < 4; i++) {
        if (dest_mask & (1 << i)) {
            if (static_cast<int>(swizz[i]) >= static_cast<int>(SwizzleChannel::C_0)) {
                ops.push_back(get_correspond_constant_with_channel(b, swizz[i]));
            } else if (offset_is_const) {
                int access_offset = offset_value % 4 + static_cast<int>(swizz[i]) - static_cast<int>(SwizzleChannel::C_X);
                spv::Id access_base = first;

                if (access_offset >= first_comp_count) {
                    access_offset -= first_comp_count;
                    access_base = second;
                }

                if (!b.isScalar(access_base)) {
                    ops.push_back(extract_vector_component(b, target_type, access_base, b.makeIntConstant(access_offset)));
                } else {
                    ops.push_back(access_base);
                }
            } else {
                if (first_comp_count != 4) {
                    LOG_ERROR("Unhandled non-const offset without a vec4 entry");
                    return spv::NoResult;
                }
                // do exactly as above, but in spirv
                spv::Id delta = b.makeIntConstant(static_cast<int>(swizz[i]) - static_cast<int>(SwizzleChannel::C_X));
                spv::Id access_offset = b.createBinOp(spv::OpIAdd, i32, offset, delta);
                access_offset = b.createBinOp(spv::OpBitwiseAnd, i32, access_offset, b.makeIntConstant(3));

                spv::Id first_base = b.createOp(spv::OpVectorExtractDynamic, target_type, { first, access_offset });
                spv::Id second_base = b.createOp(spv::OpVectorExtractDynamic, target_type, { second, access_offset });
                // select one if (int)swizz[i] - (int)SwizzleChannel::C_X < 4 - offset % 4
                spv::Id cond = b.createBinOp(spv::OpSLessThan, b.makeBoolType(), delta, first_base_threshold);
                ops.push_back(b.createOp(spv::OpSelect, target_type, { cond, first_base, second_base }));
            }
        }
    }

    if (ops.size() == 1) {
        return ops[0];
    }

    return b.createCompositeConstruct(b.makeVectorType(target_type, static_cast<int>(ops.size())), ops);
}

size_t dest_mask_to_comp_count(shader::usse::Imm4 dest_mask) {
    std::bitset<4> bs(dest_mask);
    const auto bit_count = bs.count();
    assert(bit_count <= 4 && bit_count > 0);
    return bit_count;
}

spv::Id create_access_chain(spv::Builder &b, const spv::StorageClass storage_class, const spv::Id base, const std::vector<spv::Id> &offsets) {
    spv::Builder::AccessChain access_chain{};
    access_chain.base = base;
    access_chain.indexChain = offsets;
    b.setAccessChain(access_chain);
    return b.createAccessChain(storage_class, base, offsets);
}

static const SpirvVarRegBank *get_reg_bank(const shader::usse::SpirvShaderParameters &params, shader::usse::RegisterBank reg_bank) {
    switch (reg_bank) {
    case RegisterBank::PRIMATTR:
        return &params.ins;
    case RegisterBank::SECATTR:
        return &params.uniforms;
    case RegisterBank::OUTPUT:
        return &params.outs;
    case RegisterBank::TEMP:
        return &params.temps;
    case RegisterBank::FPINTERNAL:
        return &params.internals;
    case RegisterBank::PREDICATE:
        return &params.predicates;
    case RegisterBank::INDEX:
        return &params.indexes;
    default:
        // LOG_WARN("Reg bank {} unsupported", static_cast<uint8_t>(reg_bank));
        return nullptr;
    }
}

static spv::Function *make_fx10_unpack_func(spv::Builder &b, const SpirvUtilFunctions &utils, const FeatureState &features) {
    std::vector<std::vector<spv::Decoration>> decorations;

    spv::Block *fx10_unpack_func_block;
    spv::Block *last_build_point = b.getBuildPoint();

    spv::Id type_i32 = b.makeIntType(32);
    spv::Id ivec3 = b.makeVectorType(type_i32, 3);
    spv::Id uvec3 = b.makeVectorType(b.makeUintType(32), 3);
    spv::Id type_f32 = b.makeFloatType(32);
    spv::Id type_f32_v3 = b.makeVectorType(type_f32, 3);

    spv::Function *fx10_unpack_func = b.makeFunctionEntry(
        spv::NoPrecision, type_f32_v3, "unpack3xFX10", spv::LinkageTypeMax, { type_f32 },
        decorations, &fx10_unpack_func_block);
    b.setupFunctionDebugInfo(fx10_unpack_func, "unpack3xFX10", { type_f32 }, { "to_unpack" });
    fx10_unpack_func->setReturnPrecision(spv::DecorationRelaxedPrecision);

    spv::Id extracted = fx10_unpack_func->getParamId(0);

    // Cast to int first
    extracted = b.createUnaryOp(spv::OpBitcast, type_i32, extracted);
    spv::Id vec = b.createCompositeConstruct(ivec3, { extracted, extracted, extracted });

    // vec = vec >> uvec3(0,10,20);
    // note: note entirely sure, I really hope the layout is the same as in a 32-bit little-endian integer
    const spv::Id shift_amount = b.makeCompositeConstant(uvec3, { b.makeUintConstant(0), b.makeUintConstant(10), b.makeUintConstant(20) });
    vec = b.createBinOp(spv::OpShiftRightLogical, ivec3, vec, shift_amount);

    // sign-extend the 10-bit integer:
    // vec <<= 22 (logical)
    // vec >>= 22 (arithmetic)
    spv::Id extend_amount = b.makeUintConstant(22);
    extend_amount = b.makeCompositeConstant(uvec3, { extend_amount, extend_amount, extend_amount });
    vec = b.createBinOp(spv::OpShiftLeftLogical, ivec3, vec, extend_amount);
    vec = b.createBinOp(spv::OpShiftRightArithmetic, ivec3, vec, extend_amount);

    // normalize it
    vec = convert_to_float(b, utils, vec, DataType::C10, true);

    b.makeReturn(false, vec);
    b.setBuildPoint(last_build_point);

    return fx10_unpack_func;
}

static spv::Id create_constant_vector_or_scalar(spv::Builder &b, spv::Id constant, int comp_count) {
    if (comp_count == 1) {
        return constant;
    }
    std::vector<spv::Id> oprs(comp_count, constant);
    return b.createCompositeConstruct(b.makeVectorType(b.getTypeId(constant), comp_count), oprs);
}

static spv::Function *make_fx10_pack_func(spv::Builder &b, const SpirvUtilFunctions &utils, const FeatureState &features) {
    std::vector<std::vector<spv::Decoration>> decorations;

    spv::Block *fx10_pack_func_block;
    spv::Block *last_build_point = b.getBuildPoint();

    // Basic types
    spv::Id type_u32 = b.makeUintType(32);
    spv::Id type_f32 = b.makeFloatType(32);

    // FX10 packs 3 signed 10-bit components into a single 32-bit value.
    spv::Id vec3_u32 = b.makeVectorType(type_u32, 3);
    spv::Id vec3_f32 = b.makeVectorType(type_f32, 3);

    // Create function entry: float pack3xFX10(vec3 to_pack)
    spv::Function *fx10_pack_func = b.makeFunctionEntry(
        spv::NoPrecision, type_f32, "pack3xFX10", spv::LinkageTypeMax, { vec3_f32 },
        decorations, &fx10_pack_func_block);
    b.setupFunctionDebugInfo(fx10_pack_func, "pack3xFX10", { vec3_f32 }, { "to_pack" });

    // Get function parameter id (input vector)
    spv::Id extracted = fx10_pack_func->getParamId(0);

    // Clamp input float vector to range [-2.0, 2.0]
    // This ensures values fit in signed 10-bit FX10 format range
    spv::Id min_val = create_constant_vector_or_scalar(b, b.makeFloatConstant(-2.f), 3);
    spv::Id max_val = create_constant_vector_or_scalar(b, b.makeFloatConstant(2.f), 3);
    spv::Id clamped = b.createBuiltinCall(vec3_f32, utils.std_builtins, GLSLstd450FClamp, { extracted, min_val, max_val });

    // Convert clamped float vector to signed 10-bit integer vector (normalized)
    spv::Id int_vec = convert_to_int(b, utils, clamped, DataType::C10, true);

    // Bitcast int vector to unsigned vector for safe bitwise operations
    spv::Id int_vec_u = b.createUnaryOp(spv::OpBitcast, vec3_u32, int_vec);

    // Create 10-bit mask (0x3FF) for each vector component
    spv::Id mask_10bits = b.makeCompositeConstant(vec3_u32,
        { b.makeUintConstant(0x3FF), b.makeUintConstant(0x3FF), b.makeUintConstant(0x3FF) });

    // Mask out only the lowest 10 bits for each component
    int_vec_u = b.createBinOp(spv::OpBitwiseAnd, vec3_u32, int_vec_u, mask_10bits);

    // Shift each component by (0, 10, 20) bits to pack into a single 32-bit uint
    spv::Id shifts = b.makeCompositeConstant(vec3_u32,
        { b.makeUintConstant(0), b.makeUintConstant(10), b.makeUintConstant(20) });
    int_vec_u = b.createBinOp(spv::OpShiftLeftLogical, vec3_u32, int_vec_u, shifts);

    // Combine all 3 components into a single uint using bitwise OR
    spv::Id packed = b.createCompositeExtract(int_vec_u, type_u32, 0);
    for (int i = 1; i < 3; ++i) {
        spv::Id comp = b.createCompositeExtract(int_vec_u, type_u32, i);
        packed = b.createBinOp(spv::OpBitwiseOr, type_u32, packed, comp);
    }

    // Bitcast the packed uint into a float (bitwise equivalent)
    packed = b.createUnaryOp(spv::OpBitcast, type_f32, packed);

    // Return the packed float
    b.makeReturn(false, packed);

    // Restore previous build point
    b.setBuildPoint(last_build_point);

    return fx10_pack_func;
}

static int get_packed_component_count(const DataType type) {
    if (type == DataType::C10)
        return 3;
    else
        return static_cast<int>(4 / get_data_type_size(type));
}

static spv::Function *make_unpack_func(spv::Builder &b, const FeatureState &features, DataType source_type) {
    std::vector<std::vector<spv::Decoration>> decorations;

    spv::Block *unpack_func_block;
    spv::Block *last_build_point = b.getBuildPoint();

    spv::Id type_f32 = b.makeFloatType(32);
    spv::Id type_i32 = b.makeIntType(32);
    spv::Id type_ui32 = b.makeUintType(32);

    std::string func_name;
    spv::Id output_type;
    int comp_count;
    bool is_signed;

    switch (source_type) {
    case DataType::UINT16: {
        func_name = "unpack2xU16";
        output_type = b.makeVectorType(type_ui32, 2);
        comp_count = 2;
        is_signed = false;
        break;
    }
    case DataType::INT16: {
        func_name = "unpack2xS16";
        output_type = b.makeVectorType(type_i32, 2);
        comp_count = 2;
        is_signed = true;
        break;
    }
    case DataType::UINT8: {
        func_name = "unpack4xU8";
        output_type = b.makeVectorType(type_ui32, 4);
        comp_count = 4;
        is_signed = false;
        break;
    }
    case DataType::INT8: {
        func_name = "unpack4xS8";
        output_type = b.makeVectorType(type_i32, 4);
        comp_count = 4;
        is_signed = true;
        break;
    }
    default:
        assert(false);
        return nullptr;
    }

    spv::Function *unpack_func = b.makeFunctionEntry(
        spv::NoPrecision, output_type, func_name.c_str(), spv::LinkageTypeMax, { type_f32 },
        decorations, &unpack_func_block);
    b.setupFunctionDebugInfo(unpack_func, func_name.c_str(), { type_f32 }, { "to_unpack" });
    unpack_func->setReturnPrecision(spv::DecorationRelaxedPrecision);
    spv::Id extracted = unpack_func->getParamId(0);

    const spv::Id result_type = is_signed ? type_i32 : type_ui32;
    extracted = b.createUnaryOp(spv::OpBitcast, result_type, extracted);

    const auto comp_bits = 32 / comp_count;
    spv::Id comp_bits_val = b.makeUintConstant(comp_bits);

    std::vector<spv::Id> comps;
    for (int i = 0; i < comp_count; ++i) {
        const spv::Op op = is_signed ? spv::OpBitFieldSExtract : spv::OpBitFieldUExtract;
        spv::Id comp = b.createTriOp(op, result_type, extracted, b.makeUintConstant(comp_bits * i), comp_bits_val);

        comps.push_back(comp);
    }

    auto output = b.createCompositeConstruct(output_type, comps);

    b.makeReturn(false, output);
    b.setBuildPoint(last_build_point);

    return unpack_func;
}

static spv::Function *make_pack_func(spv::Builder &b, const FeatureState &features, DataType source_type) {
    std::vector<std::vector<spv::Decoration>> decorations;

    spv::Block *pack_func_block;
    spv::Block *last_build_point = b.getBuildPoint();

    spv::Id type_ui32 = b.makeUintType(32);
    spv::Id type_i32 = b.makeIntType(32);
    spv::Id type_f32 = b.makeFloatType(32);

    std::string func_name;
    spv::Id input_type;
    int comp_count;
    bool is_signed;

    switch (source_type) {
    case DataType::UINT16: {
        func_name = "pack2xU16";
        input_type = b.makeVectorType(type_ui32, 2);
        comp_count = 2;
        is_signed = false;
        break;
    }
    case DataType::INT16: {
        func_name = "pack2xS16";
        input_type = b.makeVectorType(type_i32, 2);
        comp_count = 2;
        is_signed = true;
        break;
    }
    case DataType::UINT8: {
        func_name = "pack4xU8";
        input_type = b.makeVectorType(type_ui32, 4);
        comp_count = 4;
        is_signed = false;
        break;
    }
    case DataType::INT8: {
        func_name = "pack4xS8";
        input_type = b.makeVectorType(type_i32, 4);
        comp_count = 4;
        is_signed = true;
        break;
    }
    default:
        assert(false);
        return nullptr;
    }

    spv::Function *pack_func = b.makeFunctionEntry(
        spv::NoPrecision, type_f32, func_name.c_str(), spv::LinkageTypeMax, { input_type },
        decorations, &pack_func_block);
    b.setupFunctionDebugInfo(pack_func, func_name.c_str(), { input_type }, { "to_pack" });

    pack_func->addParamPrecision(0, spv::DecorationRelaxedPrecision);
    spv::Id extracted = pack_func->getParamId(0);
    const int comp_bits = 32 / comp_count;

    const spv::Id comp_type = b.getContainedTypeId(input_type);

    spv::Id output = b.makeUintConstant(0);
    for (int i = 0; i < comp_count; ++i) {
        spv::Id comp = extract_vector_component(b, comp_type, extracted, b.makeIntConstant(i));

        if (is_signed)
            comp = b.createUnaryOp(spv::OpBitcast, type_ui32, comp);

        output = b.createOp(spv::OpBitFieldInsert, type_ui32, { output, comp, b.makeIntConstant(comp_bits * i), b.makeIntConstant(comp_bits) });
    }

    output = b.createUnaryOp(spv::OpBitcast, type_f32, output);

    b.makeReturn(false, output);
    b.setBuildPoint(last_build_point);

    return pack_func;
}

static spv::Function *make_f16_unpack_func(spv::Builder &b, const SpirvUtilFunctions &utils, const FeatureState &features) {
    std::vector<std::vector<spv::Decoration>> decorations;

    spv::Block *f16_unpack_func_block;
    spv::Block *last_build_point = b.getBuildPoint();

    spv::Id type_ui32 = b.makeUintType(32);
    spv::Id type_f32 = b.makeFloatType(32);
    spv::Id type_f32_v2 = b.makeVectorType(type_f32, 2);

    spv::Function *f16_unpack_func = b.makeFunctionEntry(
        spv::NoPrecision, type_f32_v2, "unpack2xF16", spv::LinkageTypeMax, { type_f32 },
        decorations, &f16_unpack_func_block);
    b.setupFunctionDebugInfo(f16_unpack_func, "unpack2xF16", { type_f32 }, { "to_unpack" });
    f16_unpack_func->setReturnPrecision(spv::DecorationRelaxedPrecision);

    spv::Id extracted = f16_unpack_func->getParamId(0);

    if (features.use_f16_conversion) {
        b.addCapability(spv::CapabilityFloat16);
        const spv::Id type_f16_v2 = b.makeVectorType(b.makeFloatType(16), 2);
        extracted = b.createUnaryOp(spv::OpBitcast, type_f16_v2, extracted);
        extracted = b.createUnaryOp(spv::OpFConvert, type_f32_v2, extracted);
    } else {
        extracted = b.createUnaryOp(spv::OpBitcast, type_ui32, extracted);
        extracted = b.createBuiltinCall(type_f32_v2, utils.std_builtins, GLSLstd450UnpackHalf2x16, { extracted });
    }

    b.makeReturn(false, extracted);
    b.setBuildPoint(last_build_point);

    return f16_unpack_func;
}

static spv::Function *make_f16_pack_func(spv::Builder &b, const SpirvUtilFunctions &utils, const FeatureState &features) {
    std::vector<std::vector<spv::Decoration>> decorations;

    spv::Block *f16_pack_func_block;
    spv::Block *last_build_point = b.getBuildPoint();

    spv::Id type_ui32 = b.makeUintType(32);
    spv::Id type_f32 = b.makeFloatType(32);
    spv::Id type_f32_v2 = b.makeVectorType(type_f32, 2);

    spv::Function *f16_pack_func = b.makeFunctionEntry(
        spv::NoPrecision, type_f32, "pack2xF16", spv::LinkageTypeMax, { type_f32_v2 },
        decorations, &f16_pack_func_block);
    b.setupFunctionDebugInfo(f16_pack_func, "pack2xF16", { type_f32_v2 }, { "to_pack" });

    spv::Id extracted = f16_pack_func->getParamId(0);

    // A Vita packs a finite value too large for a half to the largest half (65504) instead of
    // infinity, though a value that rounds up to 65536 still gives infinity, and packs a NaN to
    // 0x7FFF with its sign. Other values round to the nearest half. The checks use the bits of the
    // value, so that no fast math can drop them.
    // This is done with high accuracy only: on a Vega iGPU it doubled the GPU time of a frame (the clamp alone took a
    // third more), for values that differ from the host's conversion only past 65504 or in the bits of a NaN.
    if (!features.emulate_vita_precision) {
        if (features.use_f16_conversion) {
            b.addCapability(spv::CapabilityFloat16);
            extracted = b.createUnaryOp(spv::OpBitcast, type_f32, b.createUnaryOp(spv::OpFConvert, b.makeVectorType(b.makeFloatType(16), 2), extracted));
        } else {
            extracted = b.createUnaryOp(spv::OpBitcast, type_f32, b.createBuiltinCall(type_ui32, utils.std_builtins, GLSLstd450PackHalf2x16, { extracted }));
        }
        b.makeReturn(false, extracted);
        b.setBuildPoint(last_build_point);
        return f16_pack_func;
    }

    const spv::Id type_ui32_v2 = b.makeVectorType(type_ui32, 2);
    const spv::Id type_bool_v2 = b.makeVectorType(b.makeBoolType(), 2);
    const auto uvec2_constant = [&](std::uint32_t value) {
        const spv::Id scalar = b.makeUintConstant(value);
        return b.makeCompositeConstant(type_ui32_v2, { scalar, scalar });
    };
    const spv::Id bits = b.createUnaryOp(spv::OpBitcast, type_ui32_v2, extracted);
    const spv::Id magnitude = b.createBinOp(spv::OpBitwiseAnd, type_ui32_v2, bits, uvec2_constant(0x7FFFFFFF));
    const spv::Id infinity = uvec2_constant(0x7F800000);
    const spv::Id too_large = b.createBinOp(spv::OpLogicalAnd, type_bool_v2,
        b.createBinOp(spv::OpUGreaterThanEqual, type_bool_v2, magnitude, uvec2_constant(0x47800000)), // 65536.0f
        b.createBinOp(spv::OpULessThan, type_bool_v2, magnitude, infinity));
    const spv::Id is_nan = b.createBinOp(spv::OpUGreaterThan, type_bool_v2, magnitude, infinity);
    // The largest half as a float, with the sign of the value
    const spv::Id largest = b.createUnaryOp(spv::OpBitcast, type_f32_v2,
        b.createBinOp(spv::OpBitwiseOr, type_ui32_v2,
            b.createBinOp(spv::OpBitwiseAnd, type_ui32_v2, bits, uvec2_constant(0x80000000)), uvec2_constant(0x477FE000)));
    extracted = b.createTriOp(spv::OpSelect, type_f32_v2, too_large, largest, extracted);

    if (features.use_f16_conversion) {
        b.addCapability(spv::CapabilityFloat16);
        const spv::Id type_f16_v2 = b.makeVectorType(b.makeFloatType(16), 2);
        extracted = b.createUnaryOp(spv::OpFConvert, type_f16_v2, extracted);
        extracted = b.createUnaryOp(spv::OpBitcast, type_ui32, extracted);
    } else {
        // use packHalf2x16
        extracted = b.createBuiltinCall(type_ui32, utils.std_builtins, GLSLstd450PackHalf2x16, { extracted });
    }

    // Each half of the result, with 0x7FFF and the sign for a NaN
    const spv::Id halves = b.createBinOp(spv::OpShiftRightLogical, type_ui32_v2,
        b.createCompositeConstruct(type_ui32_v2, { extracted, extracted }),
        b.makeCompositeConstant(type_ui32_v2, { b.makeUintConstant(0), b.makeUintConstant(16) }));
    const spv::Id nan_halves = b.createBinOp(spv::OpBitwiseOr, type_ui32_v2,
        b.createBinOp(spv::OpBitwiseAnd, type_ui32_v2,
            b.createBinOp(spv::OpShiftRightLogical, type_ui32_v2, bits, uvec2_constant(16)), uvec2_constant(0x8000)),
        uvec2_constant(0x7FFF));
    const spv::Id fixed_halves = b.createBinOp(spv::OpBitwiseAnd, type_ui32_v2,
        b.createTriOp(spv::OpSelect, type_ui32_v2, is_nan, nan_halves, halves), uvec2_constant(0xFFFF));
    extracted = b.createBinOp(spv::OpBitwiseOr, type_ui32,
        b.createCompositeExtract(fixed_halves, type_ui32, 0),
        b.createBinOp(spv::OpShiftLeftLogical, type_ui32, b.createCompositeExtract(fixed_halves, type_ui32, 1), b.makeUintConstant(16)));
    extracted = b.createUnaryOp(spv::OpBitcast, type_f32, extracted);

    b.makeReturn(false, extracted);
    b.setBuildPoint(last_build_point);

    return f16_pack_func;
}

static spv::Function *make_fetch_memory_func_for_array(spv::Builder &b, spv::Id buffer_container, const SpirvUniformBufferInfo &info, const int buffer_index) {
    // The address can be unaligned, so we load two words around address / 4 and combine them.
    // | = address
    // s = memory[address/4] (source)
    // f = memory[address/4+1] (friend)
    // sss|(sfff)f
    // Data inside () is what we want.

    spv::Id type_f32 = b.makeFloatType(32);
    spv::Id type_ui32 = b.makeUintType(32);
    spv::Id type_i32 = b.makeIntType(32);
    spv::Block *func_block;
    spv::Block *last_build_point = b.getBuildPoint();

    const std::string func_name = fmt::format("fetchMemoryForBuffer{}Base{}", buffer_index, info.base);

    spv::Function *fetch_func = b.makeFunctionEntry(spv::NoPrecision, type_f32, func_name.c_str(), spv::LinkageTypeMax, { type_i32 },
        {}, &func_block);
    b.setupFunctionDebugInfo(fetch_func, func_name.c_str(), { type_i32 }, { "addr" });

    spv::Id sixteen_cst = b.makeIntConstant(16);
    spv::Id eight_cst = b.makeIntConstant(8);
    spv::Id four_cst = b.makeIntConstant(4);
    spv::Id one_cst = b.makeIntConstant(1);
    spv::Id zero_cst = b.makeIntConstant(0);

    spv::Id addr = fetch_func->getParamId(0);
    spv::Id base_vector = b.createBinOp(spv::OpSDiv, type_i32, addr, sixteen_cst);
    spv::Id base_left = b.createBinOp(spv::OpSRem, type_i32, addr, sixteen_cst);
    spv::Id base_offset = b.createBinOp(spv::OpSDiv, type_i32, base_left, four_cst);
    spv::Id rem = b.createBinOp(spv::OpSRem, type_i32, base_left, four_cst);
    spv::Id rem_inv = b.createBinOp(spv::OpISub, type_i32, four_cst, rem);

    // If int was shifted by more than 32 bits in nvidia glsl, the pipeline crashes.
    // rem_inv_overflow is the flag used to make sure >> 32 is not executed.
    spv::Id rem_inv_overflow = b.createBinOp(spv::OpIEqual, b.makeBoolType(), rem_inv, four_cst);
    rem_inv = b.createTriOp(spv::OpSelect, type_i32, rem_inv_overflow, zero_cst, rem_inv);

    spv::Id rem_in_bits = b.createBinOp(spv::OpIMul, type_i32, rem, eight_cst);
    spv::Id rem_inv_in_bits = b.createBinOp(spv::OpIMul, type_i32, rem_inv, eight_cst);

    spv::Id src = b.createLoad(utils::create_access_chain(b, b.getStorageClass(buffer_container), buffer_container, { b.makeIntConstant(info.index_in_container), base_vector, base_offset }), spv::NoPrecision);

    spv::Id friend_offset = b.createBinOp(spv::OpIAdd, type_i32, base_offset, one_cst);
    spv::Id friend_vector = b.createBinOp(spv::OpIAdd, type_i32, base_vector, b.createBinOp(spv::OpSDiv, type_i32, friend_offset, b.makeIntConstant(4)));

    friend_offset = b.createBinOp(spv::OpSRem, type_i32, friend_offset, four_cst);

    spv::Id src_friend = b.createLoad(utils::create_access_chain(b, b.getStorageClass(buffer_container), buffer_container, { b.makeIntConstant(info.index_in_container), friend_vector, friend_offset }), spv::NoPrecision);
    spv::Id src_casted = b.createUnaryOp(spv::OpBitcast, type_ui32, src);
    spv::Id src_friend_casted = b.createUnaryOp(spv::OpBitcast, type_ui32, src_friend);

    spv::Id high_part = b.createBinOp(spv::OpShiftLeftLogical, type_ui32, src_casted, rem_in_bits);
    spv::Id low_part = b.createBinOp(spv::OpShiftRightLogical, type_ui32, src_friend_casted, rem_inv_in_bits);
    low_part = b.createTriOp(spv::OpSelect, type_ui32, rem_inv_overflow, b.makeUintConstant(0), low_part);

    spv::Id output = b.createBinOp(spv::OpBitwiseOr, type_ui32, high_part, low_part);
    spv::Id output_casted = b.createUnaryOp(spv::OpBitcast, type_f32, output);

    b.makeReturn(false, output_casted);
    b.setBuildPoint(last_build_point);

    return fetch_func;
}

// The buffers are one array of vectors. The GPU reads a word of it with one instruction, and 0 past its end.
static spv::Function *make_fetch_uniform_word_func(spv::Builder &b, const SpirvShaderParameters &params) {
    const spv::Id type_f32 = b.makeFloatType(32);
    const spv::Id type_i32 = b.makeIntType(32);
    spv::Block *func_block;
    spv::Block *last_build_point = b.getBuildPoint();

    spv::Function *fetch_func = b.makeFunctionEntry(spv::NoPrecision, type_f32, "fetchMemory", spv::LinkageTypeMax, { type_i32 },
        {}, &func_block);
    b.setupFunctionDebugInfo(fetch_func, "fetchMemory", { type_i32 }, { "addr" });

    const spv::Id word = b.createBinOp(spv::OpShiftRightArithmetic, type_i32, fetch_func->getParamId(0), b.makeIntConstant(2));
    const spv::Id vector = b.createBinOp(spv::OpShiftRightArithmetic, type_i32, word, b.makeIntConstant(2));
    const spv::Id component = b.createBinOp(spv::OpBitwiseAnd, type_i32, word, b.makeIntConstant(3));
    const spv::Id pointer = utils::create_access_chain(b, b.getStorageClass(params.buffer_container), params.buffer_container, { b.makeIntConstant(0), vector, component });
    b.makeReturn(false, b.createLoad(pointer, spv::NoPrecision));
    b.setBuildPoint(last_build_point);

    return fetch_func;
}

// returns a pointer to a word of a storage buffer, and whether it is inside, as the compiler checks nothing
static std::pair<spv::Id, spv::Id> get_storage_word(spv::Builder &b, const SpirvShaderParameters &params, const spv::Id addr) {
    const spv::Id i32 = b.makeIntType(32);
    const spv::Id u32 = b.makeUintType(32);
    const spv::Id boolean = b.makeBoolType();
    // rounded, so that a negative offset stays in its buffer
    const spv::Id biased = b.createUnaryOp(spv::OpBitcast, u32, b.createBinOp(spv::OpIAdd, i32, addr, b.makeIntConstant(1 << 27)));
    const spv::Id wanted = b.createBinOp(spv::OpShiftRightLogical, u32, biased, b.makeUintConstant(28));
    const spv::Id exists = b.createBinOp(spv::OpULessThan, boolean, wanted, b.makeUintConstant(params.storage_buffer_count));
    const spv::Id buffer = b.createTriOp(spv::OpSelect, u32, exists, wanted, b.makeUintConstant(0));
    const spv::Id start = b.createBinOp(spv::OpShiftLeftLogical, u32, wanted, b.makeUintConstant(28));
    const spv::Id offset = b.createBinOp(spv::OpISub, u32, b.createUnaryOp(spv::OpBitcast, u32, addr), start);
    const spv::Id word = b.createBinOp(spv::OpShiftRightLogical, u32, offset, b.makeUintConstant(2));

    const spv::Id block = create_access_chain(b, spv::StorageClassStorageBuffer, params.storage_buffers, { buffer });
    const spv::Id length = b.createOp(spv::OpArrayLength, u32, std::vector<spv::IdImmediate>{ { true, block }, { false, 0 } });
    const spv::Id inside = b.createBinOp(spv::OpLogicalAnd, boolean, exists, b.createBinOp(spv::OpULessThan, boolean, word, length));
    return { create_access_chain(b, spv::StorageClassStorageBuffer, params.storage_buffers, { buffer, b.makeIntConstant(0), word }), inside };
}

static spv::Function *make_fetch_storage_word_func(spv::Builder &b, const SpirvShaderParameters &params) {
    const spv::Id type_f32 = b.makeFloatType(32);
    const spv::Id type_i32 = b.makeIntType(32);

    spv::Block *func_block;
    spv::Block *last_build_point = b.getBuildPoint();
    spv::Function *fetch_func = b.makeFunctionEntry(spv::NoPrecision, type_f32, "fetchMemory", spv::LinkageTypeMax, { type_i32 },
        {}, &func_block);
    b.setupFunctionDebugInfo(fetch_func, "fetchMemory", { type_i32 }, { "addr" });

    const auto [pointer, inside] = get_storage_word(b, params, fetch_func->getParamId(0));
    spv::Builder::If valid(inside, spv::SelectionControlMaskNone, b);
    b.makeReturn(false, b.createLoad(pointer, spv::NoPrecision));
    valid.makeEndIf();
    b.makeReturn(false, b.makeFloatConstant(0.0f));
    b.setBuildPoint(last_build_point);

    return fetch_func;
}

static spv::Function *make_fetch_memory_func(spv::Builder &b, const SpirvShaderParameters &params) {
    if (params.storage_buffers)
        return make_fetch_storage_word_func(b, params);
    if (params.buffer_is_uniform_block && !params.buffers.empty())
        return make_fetch_uniform_word_func(b, params);

    spv::Id type_f32 = b.makeFloatType(32);
    spv::Id type_i32 = b.makeIntType(32);
    spv::Id type_bool = b.makeBoolType();

    spv::Block *func_block;
    spv::Block *last_build_point = b.getBuildPoint();

    spv::Function *fetch_func = b.makeFunctionEntry(spv::NoPrecision, type_f32, "fetchMemory", spv::LinkageTypeMax, { type_i32 },
        {}, &func_block);
    b.setupFunctionDebugInfo(fetch_func, "fetchMemory", { type_i32 }, { "addr" });

    spv::Id addr = fetch_func->getParamId(0);

    std::stack<std::unique_ptr<spv::Builder::If>> fetch_stacks;

    for (auto &[index, buffer_info] : params.buffers) {
        if (!fetch_stacks.empty()) {
            fetch_stacks.top()->makeBeginElse();
        }

        const spv::Id range_begin = b.makeIntConstant(buffer_info.base);
        const spv::Id range_end = b.makeIntConstant(buffer_info.base + buffer_info.size);

        spv::Id need1 = b.createBinOp(spv::OpSGreaterThanEqual, type_bool, addr, range_begin);
        spv::Id need2 = b.createBinOp(spv::OpSLessThan, type_bool, addr, range_end);

        spv::Id need_final = b.createBinOp(spv::OpLogicalAnd, type_bool, need1, need2);

        fetch_stacks.push(std::make_unique<spv::Builder::If>(need_final, spv::SelectionControlMaskNone, b));

        spv::Id subtracted_base = b.createBinOp(spv::OpISub, type_i32, addr, range_begin);
        spv::Function *access_func = make_fetch_memory_func_for_array(b, params.buffer_container, buffer_info, index);

        b.makeReturn(false, b.createFunctionCall(access_func, { subtracted_base }));
    }

    while (!fetch_stacks.empty()) {
        std::unique_ptr<spv::Builder::If> fetch_if = std::move(fetch_stacks.top());
        fetch_if->makeEndIf();

        fetch_stacks.pop();
    }

    b.makeReturn(false, b.makeFloatConstant(0.0f));
    b.setBuildPoint(last_build_point);

    return fetch_func;
}

spv::Id fetch_memory(spv::Builder &b, const SpirvShaderParameters &params, SpirvUtilFunctions &utils, spv::Id addr) {
    if (!utils.fetch_memory) {
        utils.fetch_memory = make_fetch_memory_func(b, params);
    }

    return b.createFunctionCall(utils.fetch_memory, { addr });
}

void fetch_memory_components(spv::Builder &b, const SpirvShaderParameters &params, SpirvUtilFunctions &utils, const FeatureState &features, Operand dest, int dest_offset, spv::Id addr, uint32_t component_size, uint32_t nb_components) {
    const spv::Id i32 = b.makeIntType(32);
    // stored by groups of 4
    std::vector<spv::Id> components;
    for (uint32_t i = 0; i < nb_components; i++) {
        const spv::Id component_addr = b.createBinOp(spv::OpIAdd, i32, addr, b.makeIntConstant(static_cast<int>(i * component_size)));
        const spv::Id word = b.createUnaryOp(spv::OpBitcast, i32, fetch_memory(b, params, utils, component_addr));
        const spv::Id byte = b.createBinOp(spv::OpBitwiseAnd, i32, component_addr, b.makeIntConstant(3));
        const spv::Id shift = b.createBinOp(spv::OpShiftLeftLogical, i32, byte, b.makeIntConstant(3));
        components.push_back(b.createOp(spv::OpBitFieldSExtract, i32, { word, shift, b.makeIntConstant(static_cast<int>(component_size * 8)) }));

        if (components.size() == 4 || i == nb_components - 1) {
            const spv::Id value = components.size() == 1 ? components[0] : b.createCompositeConstruct(b.makeVectorType(i32, static_cast<int>(components.size())), components);
            store(b, params, utils, features, dest, value, (1 << components.size()) - 1, dest_offset);
            dest.num += component_size;
            components.clear();
        }
    }
}

void store_memory(spv::Builder &b, const SpirvShaderParameters &params, SpirvUtilFunctions &utils, spv::Id addr, spv::Id value) {
    if (!utils.store_memory) {
        const auto previous_block = b.getBuildPoint();
        const auto i32 = b.makeIntType(32);
        const auto u32 = b.makeUintType(32);
        const auto boolean = b.makeBoolType();
        spv::Block *entry;
        auto func = b.makeFunctionEntry(spv::NoPrecision, b.makeVoidType(), "storeMemory", spv::LinkageTypeMax,
            { i32, b.makeFloatType(32) }, {}, &entry);
        utils.store_memory = func;
        const auto address = func->getParamId(0);
        const auto data = func->getParamId(1);
        if (params.storage_buffers) {
            const auto [pointer, inside] = get_storage_word(b, params, address);
            spv::Builder::If valid(inside, spv::SelectionControlMaskNone, b);
            b.createStore(data, pointer);
            valid.makeEndIf();
            b.makeReturn(false);
            b.setBuildPoint(previous_block);
            b.createFunctionCall(func, { addr, value });
            return;
        }
        const auto aligned = b.createBinOp(spv::OpIEqual, boolean,
            b.createBinOp(spv::OpBitwiseAnd, i32, address, b.makeIntConstant(3)), b.makeIntConstant(0));
        for (const auto &[index, buffer] : params.buffers) {
            const auto begin = b.makeIntConstant(buffer.base);
            const auto in_range = b.createBinOp(spv::OpLogicalAnd, boolean,
                b.createBinOp(spv::OpSGreaterThanEqual, boolean, address, begin),
                b.createBinOp(spv::OpSLessThanEqual, boolean, address, b.makeIntConstant(buffer.base + buffer.size - 4)));
            spv::Builder::If match(b.createBinOp(spv::OpLogicalAnd, boolean, aligned, in_range), spv::SelectionControlMaskNone, b);
            const auto relative = b.createBinOp(spv::OpISub, i32, address, begin);
            const auto word = b.createBinOp(spv::OpSDiv, i32, relative, b.makeIntConstant(4));
            const auto ptr = create_access_chain(b, b.getStorageClass(params.buffer_container), params.buffer_container,
                { b.makeIntConstant(buffer.index_in_container),
                    b.createBinOp(spv::OpSDiv, i32, word, b.makeIntConstant(4)),
                    b.createBinOp(spv::OpSRem, i32, word, b.makeIntConstant(4)) });
            b.createStore(data, ptr);
            const auto global_word = b.createBinOp(spv::OpSDiv, i32, address, b.makeIntConstant(4));
            const auto dirty = create_access_chain(b, b.getStorageClass(params.buffer_container), params.buffer_container,
                { b.makeIntConstant(params.buffer_dirty_member),
                    b.createBinOp(spv::OpSDiv, i32, global_word, b.makeIntConstant(32)) });
            const auto bit = b.createBinOp(spv::OpShiftLeftLogical, u32, b.makeUintConstant(1),
                b.createBinOp(spv::OpSRem, i32, global_word, b.makeIntConstant(32)));
            b.createOp(spv::OpAtomicOr, u32, { dirty, b.makeUintConstant(spv::ScopeDevice), b.makeUintConstant(0), bit });
            b.makeReturn(false);
            match.makeEndIf();
        }
        b.makeReturn(false);
        b.setBuildPoint(previous_block);
    }
    b.createFunctionCall(utils.store_memory, { addr, value });
}

static spv::Id make_or_get_buffer_ptr(spv::Builder &b, shader::usse::utils::SpirvUtilFunctions &utils, int nb_components, int stride = 16, bool is_write = false) {
    const int buffer_utils_idx = (stride == 4) ? 0 : nb_components;

    if (utils.buffer_address_vec[buffer_utils_idx][is_write])
        return utils.buffer_address_vec[buffer_utils_idx][is_write];

    const spv::Id f32 = b.makeFloatType(32);
    const spv::Id vec = shader::usse::utils::make_vector_or_scalar_type(b, f32, nb_components);
    const spv::Id runtime_array = b.makeRuntimeArray(vec);
    // always a stride of 16, even if the array size is less
    b.addDecoration(runtime_array, spv::DecorationArrayStride, stride);
    const spv::Id buffer_data = b.makeStructType({ runtime_array }, fmt::format("buffer_ptr{}_s{}", nb_components, stride).c_str());
    b.addDecoration(buffer_data, spv::DecorationBlock);
    b.addMemberName(buffer_data, 0, "data");
    // non-writable for the time being
    if (is_write)
        b.addMemberDecoration(buffer_data, 0, spv::DecorationNonReadable);
    else
        b.addMemberDecoration(buffer_data, 0, spv::DecorationNonWritable);
    b.addMemberDecoration(buffer_data, 0, spv::DecorationOffset, 0);

    utils.buffer_address_vec[buffer_utils_idx][is_write] = b.makePointer(spv::StorageClassPhysicalStorageBuffer, buffer_data);
    return utils.buffer_address_vec[buffer_utils_idx][is_write];
}

void buffer_address_access(spv::Builder &b, const SpirvShaderParameters &params, SpirvUtilFunctions &utils, const FeatureState &features, Operand dest, int dest_offset, spv::Id addr, uint32_t component_size, uint32_t nb_components, int buffer_idx, bool is_buffer_store) {
    if (nb_components == 0)
        return;
    if (is_buffer_store && component_size != sizeof(uint32_t)) {
        LOG_ERROR("non-32 bit buffer store is not implemented! Please report it to the devs.");
        return;
    }

    const spv::Id i32 = b.makeIntType(32);
    const spv::Id u32 = b.makeUintType(32);
    const spv::Id zero = b.makeIntConstant(0);

    spv::Id buffer_idx_val;
    if (buffer_idx == -1) {
        const spv::Id bool_type = b.makeBoolType();

        // Round to the nearest 2^28 boundary so negative offsets keep their buffer index.
        const spv::Id biased = b.createBinOp(spv::OpIAdd, i32, addr, b.makeIntConstant(1 << 27));
        buffer_idx_val = b.createBinOp(spv::OpShiftRightLogical, i32, biased, b.makeIntConstant(28));

        if (params.buffer_count > 0) {
            const spv::Id max_idx = b.makeIntConstant(params.buffer_count - 1);
            spv::Id out_of_range = b.createBinOp(spv::OpSGreaterThan, bool_type, buffer_idx_val, max_idx);
            buffer_idx_val = b.createTriOp(spv::OpSelect, i32, out_of_range, max_idx, buffer_idx_val);
            out_of_range = b.createBinOp(spv::OpSLessThan, bool_type, buffer_idx_val, zero);
            buffer_idx_val = b.createTriOp(spv::OpSelect, i32, out_of_range, zero, buffer_idx_val);
        }

        const spv::Id idx_hi = b.createBinOp(spv::OpShiftLeftLogical, i32, buffer_idx_val, b.makeIntConstant(28));
        addr = b.createBinOp(spv::OpISub, i32, addr, idx_hi);
    } else {
        buffer_idx_val = b.makeIntConstant(buffer_idx);
    }

    spv::Id buffer_bounds = utils::create_access_chain(b, spv::StorageClassUniform, params.render_info_id, { b.makeIntConstant(params.buffer_bounds_id), buffer_idx_val });
    buffer_bounds = b.createLoad(buffer_bounds, spv::NoPrecision);
    const spv::Id lower_bound = b.createCompositeExtract(buffer_bounds, i32, 0);
    const spv::Id upper_bound = b.createCompositeExtract(buffer_bounds, i32, 1);

    spv::Id buffer_address = utils::create_access_chain(b, spv::StorageClassUniform, params.render_info_id, { b.makeIntConstant(params.buffer_addresses_id), buffer_idx_val });
    buffer_address = b.createLoad(buffer_address, spv::NoPrecision);
    // add the offset from the base address
    buffer_address = add_uvec2_int(b, buffer_address, addr);

    const spv::Id bool_type = b.makeBoolType();
    const spv::Id address_low_bits = b.createCompositeExtract(buffer_address, u32, 0);
    const spv::Id alignment_u32 = b.createBinOp(spv::OpBitwiseAnd, u32, address_low_bits, b.makeUintConstant(0b11));
    const spv::Id alignment = b.createUnaryOp(spv::OpBitcast, i32, alignment_u32);
    const spv::Id access_start = b.createBinOp(spv::OpISub, i32, addr, alignment);

    spv::Id access_end;
    spv::Id offsets_valid = b.createBinOp(spv::OpSLessThanEqual, bool_type, access_start, addr);
    if (component_size == sizeof(uint32_t)) {
        access_end = b.createBinOp(spv::OpIAdd, i32, access_start, b.makeIntConstant(nb_components * sizeof(uint32_t)));
    } else {
        const uint32_t last_component_offset = (nb_components - 1) * component_size;
        const spv::Id last_addr = b.createBinOp(spv::OpIAdd, i32, addr, b.makeIntConstant(last_component_offset));
        spv::Id last_alignment = b.createBinOp(spv::OpIAdd, u32, address_low_bits, b.makeUintConstant(last_component_offset));
        last_alignment = b.createBinOp(spv::OpBitwiseAnd, u32, last_alignment, b.makeUintConstant(0b11));
        last_alignment = b.createUnaryOp(spv::OpBitcast, i32, last_alignment);
        const spv::Id last_access = b.createBinOp(spv::OpISub, i32, last_addr, last_alignment);
        access_end = b.createBinOp(spv::OpIAdd, i32, last_access, b.makeIntConstant(sizeof(uint32_t)));
        offsets_valid = b.createBinOp(spv::OpLogicalAnd, bool_type, offsets_valid,
            b.createBinOp(spv::OpSGreaterThanEqual, bool_type, last_addr, addr));
        offsets_valid = b.createBinOp(spv::OpLogicalAnd, bool_type, offsets_valid,
            b.createBinOp(spv::OpSLessThanEqual, bool_type, last_access, last_addr));
    }

    spv::Id access_valid = b.createBinOp(spv::OpLogicalAnd, bool_type, offsets_valid,
        b.createBinOp(spv::OpSGreaterThan, bool_type, access_end, access_start));
    access_valid = b.createBinOp(spv::OpLogicalAnd, bool_type, access_valid,
        b.createBinOp(spv::OpSGreaterThanEqual, bool_type, access_start, lower_bound));
    access_valid = b.createBinOp(spv::OpLogicalAnd, bool_type, access_valid,
        b.createBinOp(spv::OpSLessThanEqual, bool_type, access_end, upper_bound));

    utils.halves.uncertain = true;
    spv::Builder::If valid_access(access_valid, spv::SelectionControlMaskNone, b);

    if (component_size == sizeof(uint32_t)) {
        // The loads and stores below require 4-byte alignment.
        const spv::Id low_bits = b.createBinOp(spv::OpBitwiseAnd, u32, address_low_bits, b.makeUintConstant(~3u));
        buffer_address = b.createCompositeInsert(low_bits, buffer_address, b.getTypeId(buffer_address), 0);

        int buffer_idx_vec4 = 0;
        if (nb_components >= 4) {
            // first copy them 4 by 4 (using the fact that we can do 4-byte aligned reads)
            const spv::Id buffer_container = make_or_get_buffer_ptr(b, utils, 4, 16, is_buffer_store);
            const spv::Id buffer_address_vec4 = b.createUnaryOp(spv::OpBitcast, buffer_container, buffer_address);
            while (nb_components >= 4) {
                spv::Id accessed = utils::create_access_chain(b, spv::StorageClassPhysicalStorageBuffer, buffer_address_vec4, { zero, b.makeIntConstant(buffer_idx_vec4) });

                if (is_buffer_store) {
                    spv::Id data = load(b, params, utils, features, dest, 0b1111, dest_offset);
                    b.createStore(data, accessed, spv::MemoryAccessAlignedMask, spv::ScopeMax, 4);
                } else {
                    accessed = b.createLoad(accessed, spv::NoPrecision, spv::MemoryAccessAlignedMask, spv::ScopeMax, 4);
                    store(b, params, utils, features, dest, accessed, 0b1111, dest_offset);
                }

                dest.num += 4;
                nb_components -= 4;
                buffer_idx_vec4++;
            }
        }

        assert(nb_components < 4);
        if (nb_components > 0) {
            // do one last load for the at most 3 last components
            const spv::Id buffer_container = make_or_get_buffer_ptr(b, utils, nb_components, 16, is_buffer_store);
            const spv::Id buffer_address_vec = b.createUnaryOp(spv::OpBitcast, buffer_container, buffer_address);

            spv::Id accessed = utils::create_access_chain(b, spv::StorageClassPhysicalStorageBuffer, buffer_address_vec, { zero, b.makeIntConstant(buffer_idx_vec4) });

            if (is_buffer_store) {
                spv::Id data = load(b, params, utils, features, dest, (1 << nb_components) - 1, dest_offset);
                b.createStore(data, accessed, spv::MemoryAccessAlignedMask, spv::ScopeMax, 4);
            } else {
                accessed = b.createLoad(accessed, spv::NoPrecision, spv::MemoryAccessAlignedMask, spv::ScopeMax, 4);
                store(b, params, utils, features, dest, accessed, (1 << nb_components) - 1, dest_offset);
            }
        }
    } else {
        // less optimized
        // TODO: if the gpu supports it, load it as a u16vec4 / u8vec4
        const spv::Id buffer_container = make_or_get_buffer_ptr(b, utils, 1, 4);
        // pack the component by groups of 4 (except possible the last ones) when storing them
        std::vector<spv::Id> loaded_components;

        for (uint32_t component_idx = 0; component_idx < nb_components; component_idx++) {
            spv::Id component_addr = add_uvec2_uint(b, buffer_address, b.makeUintConstant(component_idx * component_size));
            // we must make it 4-byte aligned
            spv::Id addr_low_bits = b.createCompositeExtract(component_addr, u32, 0);
            spv::Id alignment = b.createBinOp(spv::OpBitwiseAnd, u32, addr_low_bits, b.makeUintConstant(0b11));
            addr_low_bits = b.createBinOp(spv::OpBitwiseAnd, u32, addr_low_bits, b.makeUintConstant(~3u));
            component_addr = b.createCompositeInsert(addr_low_bits, component_addr, b.getTypeId(component_addr), 0);

            // now we can finally load it
            component_addr = b.createUnaryOp(spv::OpBitcast, buffer_container, component_addr);
            spv::Id loaded = utils::create_access_chain(b, spv::StorageClassPhysicalStorageBuffer, component_addr, { zero, zero });
            loaded = b.createLoad(loaded, spv::NoPrecision, spv::MemoryAccessAlignedMask, spv::ScopeMax, 4);

            // now keep only the interesting 8/16 bits
            loaded = b.createUnaryOp(spv::OpBitcast, i32, loaded);
            spv::Id shift = b.createBinOp(spv::OpShiftLeftLogical, u32, alignment, b.makeUintConstant(3)); // 1 byte = 8 bits
            loaded = b.createOp(spv::OpBitFieldSExtract, i32, { loaded, shift, b.makeIntConstant(component_size * 8) });

            loaded_components.push_back(loaded);

            if (loaded_components.size() == 4 || component_idx == nb_components - 1) {
                spv::Id component_vec;
                if (loaded_components.size() == 1) {
                    component_vec = loaded_components[0];
                } else {
                    component_vec = b.createCompositeConstruct(b.makeVectorType(i32, loaded_components.size()), loaded_components);
                }
                store(b, params, utils, features, dest, component_vec, (1 << loaded_components.size()) - 1, dest_offset);

                dest.num += component_size;
                loaded_components.clear();
            }
        }
    }

    valid_access.makeEndIf();
    utils.halves.uncertain = false;
}

spv::Id unpack_one(spv::Builder &b, SpirvUtilFunctions &utils, const FeatureState &features, spv::Id scalar, const DataType type) {
    switch (type) {
    case DataType::INT8:
    case DataType::UINT8:
    case DataType::UINT16:
    case DataType::INT16: {
        auto iter = utils.unpack_funcs.find(type);
        if (iter == utils.unpack_funcs.end()) {
            iter = utils.unpack_funcs.emplace(type, make_unpack_func(b, features, type)).first;
        }
        return b.createFunctionCall(iter->second, { scalar });
    }
    case DataType::F16: {
        auto iter = utils.unpack_funcs.find(type);
        if (iter == utils.unpack_funcs.end()) {
            iter = utils.unpack_funcs.emplace(type, make_f16_unpack_func(b, utils, features)).first;
        }
        return b.createFunctionCall(iter->second, { scalar });
    }
    case DataType::C10: {
        if (!utils.unpack_fx10) {
            utils.unpack_fx10 = make_fx10_unpack_func(b, utils, features);
        }

        return b.createFunctionCall(utils.unpack_fx10, { scalar });
    }
    default: {
        LOG_ERROR("Unsupported unpack type: 0x{:0X}", fmt::underlying(type));
        break;
    }
    }

    return spv::NoResult;
}

spv::Id pack_one(spv::Builder &b, SpirvUtilFunctions &utils, const FeatureState &features, spv::Id vec, const DataType source_type) {
    switch (source_type) {
    case DataType::INT8:
    case DataType::UINT8:
    case DataType::UINT16:
    case DataType::INT16: {
        auto iter = utils.pack_funcs.find(source_type);
        if (iter == utils.pack_funcs.end()) {
            iter = utils.pack_funcs.emplace(source_type, make_pack_func(b, features, source_type)).first;
        }
        return b.createFunctionCall(iter->second, { vec });
    }
    case DataType::C10: {
        if (!utils.pack_fx10) {
            utils.pack_fx10 = make_fx10_pack_func(b, utils, features);
        }
        return b.createFunctionCall(utils.pack_fx10, { vec });
    }
    case DataType::F16: {
        auto iter = utils.pack_funcs.find(source_type);
        if (iter == utils.pack_funcs.end()) {
            iter = utils.pack_funcs.emplace(source_type, make_f16_pack_func(b, utils, features)).first;
        }
        return b.createFunctionCall(iter->second, { vec });
    }

    default: {
        LOG_ERROR("Unsupported pack type: 0x{:0X}", fmt::underlying(source_type));
        break;
    }
    }

    return spv::NoResult;
}

static spv::Id apply_modifiers(spv::Builder &b, const SpirvUtilFunctions &utils, const shader::usse::RegisterFlags flags, spv::Id val) {
    spv::Id contained_type = b.getTypeId(val);

    if (!b.isScalarType(contained_type)) {
        contained_type = b.getContainedTypeId(contained_type);
    }

    const bool is_int = b.isIntType(contained_type);
    const bool is_uint = b.isUintType(contained_type);

    const int num_comp = b.getNumComponents(val);
    spv::Id dest_type = b.getTypeId(val);

    spv::Id result = val;

    if (flags & shader::usse::RegisterFlags::Absolute) {
        // Absolute the result
        if (is_uint) {
            // It's already > 0, what do you expect more
            return result;
        }

        result = b.createBuiltinCall(dest_type, utils.std_builtins, GLSLstd450FAbs, { result });
    }

    // Apply modifier flags
    if (flags & shader::usse::RegisterFlags::Negative) {
        if (is_int || is_uint) {
            const spv::Id c0 = is_int ? b.makeIntConstant(0) : b.makeUintConstant(0);
            const std::vector<spv::Id> ops(num_comp, c0);
            result = b.createBinOp(spv::OpISub, dest_type, (num_comp == 1) ? c0 : b.makeCompositeConstant(dest_type, ops), result);
        } else {
            // Subtracting a float from zero turns -0 into +0, and the sign of a zero decides the
            // sign of a reciprocal taken from it, so negate rather than subtract.
            result = b.createUnaryOp(spv::OpFNegate, dest_type, result);
        }
    }

    return result;
}

// an index outside of the array is compared with each register that the program wrote to
constexpr size_t MAX_INDEXED_WRITTEN = 32;

// reads secondary attributes from the uniform block, with an offset known at run time, in the array that starts at base
static spv::Id load_indexed_uniforms(spv::Builder &b, const SpirvShaderParameters &params, const SpirvUtilFunctions &utils, const spv::Id offset, const int base, const Swizzle4 &swizz, const Imm4 dest_mask) {
    const spv::Id i32 = b.makeIntType(32);
    const spv::Id f32 = b.makeFloatType(32);
    const spv::Id bool_type = b.makeBoolType();
    const auto add = [&](const spv::Id value, const int constant) {
        return constant ? b.createBinOp(spv::OpIAdd, i32, value, b.makeIntConstant(constant)) : value;
    };

    const auto read = [&](const auto &read_register) {
        std::vector<spv::Id> components;
        for (int i = 0; i < 4; i++) {
            if (!(dest_mask & (1 << i)))
                continue;
            if (static_cast<int>(swizz[i]) >= static_cast<int>(SwizzleChannel::C_0))
                components.push_back(get_correspond_constant_with_channel(b, swizz[i]));
            else
                components.push_back(read_register(static_cast<int>(swizz[i]) - static_cast<int>(SwizzleChannel::C_X)));
        }
        return components.size() == 1 ? components[0] : b.createCompositeConstruct(b.makeVectorType(f32, static_cast<int>(components.size())), components);
    };

    if (params.register_block) {
        return read([&](const int delta) {
            return b.createLoad(create_access_chain(b, spv::StorageClassUniform, params.register_block, { b.makeIntConstant(0), add(offset, delta) }), spv::NoPrecision);
        });
    }

    const auto read_block = [&](const int delta) {
        const spv::Id word = add(offset, delta + static_cast<int>(params.block_reg_word) - static_cast<int>(params.block_reg_start));
        const spv::Id vector = b.createBinOp(spv::OpShiftRightArithmetic, i32, word, b.makeIntConstant(2));
        const spv::Id component = b.createBinOp(spv::OpBitwiseAnd, i32, word, b.makeIntConstant(3));
        const spv::Id pointer = create_access_chain(b, b.getStorageClass(params.buffer_container), params.buffer_container, { b.makeIntConstant(0), vector, component });
        return b.createLoad(pointer, spv::NoPrecision);
    };
    if (params.literal_regs.empty() && !utils.secattr_written)
        return read(read_block);

    const int block_start = static_cast<int>(params.block_reg_start);
    const int block_count = static_cast<int>(params.block_reg_count);
    const auto is_uniform = [&](const int reg) {
        return reg >= block_start && reg < block_start + block_count && !utils.written_secattrs.contains(reg);
    };
    // the registers around the first one that still hold the uniforms
    int start = block_start;
    int count = block_count;
    if (utils.secattr_written) {
        start = base;
        while (is_uniform(base) && is_uniform(start - 1))
            start--;
        int end = base;
        while (is_uniform(end))
            end++;
        int last_channel = 0;
        for (int i = 0; i < 4; i++) {
            const int channel = static_cast<int>(swizz[i]) - static_cast<int>(SwizzleChannel::C_X);
            if ((dest_mask & (1 << i)) && channel < 4)
                last_channel = std::max(last_channel, channel);
        }
        count = std::max(end - start - last_channel, 0);
    }

    const spv::Id in_block = b.createBinOp(spv::OpULessThan, bool_type, add(offset, -start), b.makeIntConstant(count));
    const int component_count = static_cast<int>(dest_mask_to_comp_count(dest_mask));
    const spv::Id result = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, component_count == 1 ? f32 : b.makeVectorType(f32, component_count), "indexed");
    spv::Builder::If block_or_others(in_block, spv::SelectionControlMaskNone, b);
    b.createStore(read(read_block), result);
    block_or_others.makeBeginElse();
    b.createStore(read([&](const int delta) {
        const spv::Id reg = add(offset, delta);
        spv::Id value = b.makeFloatConstant(0.0f);
        const auto replace = [&](const int number, const spv::Id other) {
            value = b.createTriOp(spv::OpSelect, f32, b.createBinOp(spv::OpIEqual, bool_type, reg, b.makeIntConstant(number)), other, value);
        };
        if (utils.secattr_written)
            value = b.createTriOp(spv::OpSelect, f32, b.createBinOp(spv::OpULessThan, bool_type, add(reg, -block_start), b.makeIntConstant(block_count)), read_block(delta), value);
        for (const auto &[number, literal] : params.literal_regs)
            replace(static_cast<int>(number), literal);
        for (const int number : utils.written_secattrs)
            replace(number, b.createLoad(create_access_chain(b, spv::StorageClassPrivate, params.uniforms, { b.makeIntConstant(number >> 2), b.makeIntConstant(number & 3) }), spv::NoPrecision));
        return value;
    }),
        result);
    block_or_others.makeEndIf();
    return b.createLoad(result, spv::NoPrecision);
}

spv::Id UnroundedHalves::variable(spv::Builder &b, uint32_t half) {
    spv::Id &variable = variables[half];
    if (!variable)
        variable = b.createVariable(spv::NoPrecision, spv::StorageClassPrivate, b.makeFloatType(32), "unrounded");
    return variable;
}

static bool holds_halves(RegisterBank bank) {
    return bank == RegisterBank::TEMP || bank == RegisterBank::PRIMATTR || bank == RegisterBank::SECATTR || bank == RegisterBank::OUTPUT;
}

// NoResult if one of the unrounded values is not known
static spv::Id load_unrounded_halves(spv::Builder &b, SpirvUtilFunctions &utils, const Operand &op, const Imm4 dest_mask, const int shift_offset) {
    UnroundedHalves &halves = utils.halves;
    std::array<uint32_t, 4> keys{};
    bool has_register = false;
    for (int i = 0; i < 4; i++) {
        const int channel = static_cast<int>(op.swizzle[i]) - static_cast<int>(SwizzleChannel::C_X);
        if (!(dest_mask & (1 << i)) || channel >= 4)
            continue;
        keys[i] = UnroundedHalves::key(op.bank, op.num + shift_offset + channel / 2, channel % 2);
        if (!halves.known.contains(keys[i]))
            return spv::NoResult;
        has_register = true;
    }
    if (!has_register)
        return spv::NoResult;

    std::vector<spv::Id> components;
    for (int i = 0; i < 4; i++) {
        if (!(dest_mask & (1 << i)))
            continue;
        if (static_cast<int>(op.swizzle[i]) >= static_cast<int>(SwizzleChannel::C_0))
            components.push_back(get_correspond_constant_with_channel(b, op.swizzle[i]));
        else
            components.push_back(b.createLoad(halves.variable(b, keys[i]), spv::NoPrecision));
    }
    return components.size() == 1 ? components[0] : b.createCompositeConstruct(b.makeVectorType(b.makeFloatType(32), static_cast<int>(components.size())), components);
}

// before the registers are written
static void keep_unrounded_halves(spv::Builder &b, SpirvUtilFunctions &utils, const Operand &dest, const spv::Id source, const uint8_t dest_mask, const int offset) {
    UnroundedHalves &halves = utils.halves;
    if (!holds_halves(dest.bank)) {
        // an indexed store can be to any of them
        if (dest.bank == RegisterBank::INDEXED1 || dest.bank == RegisterBank::INDEXED2)
            halves.known.clear();
        return;
    }
    if (dest.type != DataType::F16) {
        const int size = dest.type == DataType::C10 ? 4 : static_cast<int>(get_data_type_size(dest.type));
        for (int i = 0; i < 4; i++) {
            if (!(dest_mask & (1 << i)))
                continue;
            const int word = dest.num + offset + i * size / 4;
            halves.known.erase(UnroundedHalves::key(dest.bank, word, size == 2 ? i % 2 : 0));
            if (size != 2)
                halves.known.erase(UnroundedHalves::key(dest.bank, word, 1));
        }
        return;
    }

    const int component_count = b.getNumComponents(source);
    int component = 0;
    for (int i = 0; i < 4; i++) {
        if (!(dest_mask & (1 << i)))
            continue;
        const uint32_t half = UnroundedHalves::key(dest.bank, dest.num + offset + i / 2, i % 2);
        if (halves.uncertain) {
            halves.known.erase(half);
            continue;
        }
        const spv::Id value = component_count == 1 ? source : b.createCompositeExtract(source, b.makeFloatType(32), std::min(component++, component_count - 1));
        b.createStore(value, halves.variable(b, half));
        halves.known.insert(half);
    }
}

spv::Id load(spv::Builder &b, const SpirvShaderParameters &params, SpirvUtilFunctions &utils, const FeatureState &features, Operand op, const Imm4 dest_mask, int shift_offset) {
    spv::Id type_f32 = b.makeFloatType(32);

    if (utils.halves.usable && op.type == DataType::F16 && holds_halves(op.bank)) {
        if (const spv::Id unrounded = load_unrounded_halves(b, utils, op, dest_mask, shift_offset); unrounded != spv::NoResult)
            return apply_modifiers(b, utils, op.flags, unrounded);
    }

    if (op.bank == RegisterBank::GLOBAL) {
        if (op.num == GLOBAL_REG_FRONT_FACING && params.front_facing_id != 0) {
            const bool integral_signed = is_signed_integer_data_type(op.type);
            const bool integral_unsigned = is_unsigned_integer_data_type(op.type);
            const spv::Id scalar_type = integral_signed ? b.makeIntType(32)
                                                        : (integral_unsigned ? b.makeUintType(32) : type_f32);
            const spv::Id one = integral_signed ? b.makeIntConstant(1)
                                                : (integral_unsigned ? b.makeUintConstant(1) : b.makeFloatConstant(1.0f));
            const spv::Id zero = integral_signed ? b.makeIntConstant(0)
                                                 : (integral_unsigned ? b.makeUintConstant(0) : b.makeFloatConstant(0.0f));

            const spv::Id is_front = b.createLoad(params.front_facing_id, spv::NoPrecision);
            spv::Id flag = b.createTriOp(spv::OpSelect, scalar_type, is_front, zero, one);

            const auto comp_count = dest_mask_to_comp_count(dest_mask);
            if (comp_count > 1) {
                std::vector<spv::Id> comps(comp_count, flag);
                flag = b.createCompositeConstruct(b.makeVectorType(scalar_type, static_cast<int>(comp_count)), comps);
            }

            return apply_modifiers(b, utils, op.flags, flag);
        }

        LOG_WARN_ONCE("Unhandled USSE global register g{} read as zero", op.num);
    }

    if (op.bank == RegisterBank::FPCONSTANT) {
        const bool integral_unsigned = (op.type == DataType::UINT32) || (op.type == DataType::UINT16);
        const bool integral_signed = (op.type == DataType::INT32) || (op.type == DataType::INT16);
        std::vector<spv::Id> consts;

        auto handle_unexpect_swizzle = [&](const SwizzleChannel ch) {
#define GEN_CONSTANT(cnst)                                           \
    if (integral_unsigned)                                           \
        return b.makeUintConstant(static_cast<std::uint32_t>(cnst)); \
    else if (integral_signed)                                        \
        return b.makeIntConstant(static_cast<std::uint32_t>(cnst));  \
    else                                                             \
        return b.makeFloatConstant(static_cast<float>(cnst))
            switch (ch) {
            case SwizzleChannel::C_0:
                GEN_CONSTANT(0);
                break;
            case SwizzleChannel::C_1:
                GEN_CONSTANT(1);
                break;
            case SwizzleChannel::C_2:
                GEN_CONSTANT(2);
                break;
            case SwizzleChannel::C_H:
                GEN_CONSTANT(0.5f);
                break;
            default: break;
            }

            return spv::NoResult;

#undef GEN_CONSTANT
        };

        // https://wiki.henkaku.xyz/vita/SGX543#Constants
        // Load constants. Ignore mask
        if ((op.type == DataType::F32) || (op.type == DataType::UINT32) || (op.type == DataType::INT32)) {
            auto get_f32_from_bank = [&](const int num) -> spv::Id {
                int swizz_val = static_cast<int>(op.swizzle[num]) - static_cast<int>(SwizzleChannel::C_X);
                if (swizz_val >= 4)
                    return handle_unexpect_swizzle(op.swizzle[num]);

                uint32_t value = 0;
                // bank 1 is only used for channel 1
                if (swizz_val == 1) {
                    value = usse::f32_constant_table_bank_1_raw[op.num];
                } else {
                    value = usse::f32_constant_table_bank_0_raw[op.num];
                }

                if (integral_unsigned)
                    return b.makeUintConstant(value);
                else if (integral_signed)
                    return b.makeIntConstant(value);
                else
                    return b.makeFloatConstant(std::bit_cast<float>(value));
            };

            for (int i = 0; i < 4; i++) {
                if (dest_mask & (1 << i)) {
                    consts.push_back(get_f32_from_bank(i));
                }
            }
        } else if ((op.type == DataType::F16) || (op.type == DataType::UINT16) || (op.type == DataType::INT16)) {
            auto get_f16_from_bank = [&](const int num) -> spv::Id {
                const int swizz_val = static_cast<int>(op.swizzle[num]) - static_cast<int>(SwizzleChannel::C_X);
                if (swizz_val >= 4)
                    return handle_unexpect_swizzle(op.swizzle[num]);

                float value = 0.f;
                switch (swizz_val) {
                case 1:
                    value = usse::f16_constant_table_bank1[op.num];
                    break;

                case 2:
                    value = usse::f16_constant_table_bank2[op.num];
                    break;

                case 3:
                    value = usse::f16_constant_table_bank3[op.num];
                    break;

                default:
                    value = usse::f16_constant_table_bank0[op.num];
                    break;
                }

                if (integral_unsigned || integral_signed) {
                    uint16_t value_int = util::encode_flt16(value);
                    if (integral_unsigned)
                        return b.makeUintConstant(value_int);
                    else
                        return b.makeIntConstant(static_cast<int16_t>(value));
                } else {
                    return b.makeFloatConstant(value);
                }
            };

            for (int i = 0; i < 4; i++) {
                if (dest_mask & (1 << i)) {
                    consts.push_back(get_f16_from_bank(i));
                }
            }
        }

        if (consts.size() == 1) {
            return apply_modifiers(b, utils, op.flags, consts[0]);
        } else {
            spv::Id result = b.makeCompositeConstant(b.makeVectorType(type_f32, static_cast<int>(consts.size())), consts);
            return apply_modifiers(b, utils, op.flags, result);
        }
    }

    if (op.bank == RegisterBank::FPINTERNAL) {
        // Automatically F32
        switch (op.type) {
        case DataType::F16: {
            op.type = DataType::F32;
            break;
        }

        case DataType::INT16:
        case DataType::INT8: {
            op.type = DataType::INT32;
            break;
        }

        case DataType::UINT16:
        case DataType::UINT8: {
            op.type = DataType::UINT32;
            break;
        }

        default:
            break;
        }

        op.num <<= 2;
        shift_offset <<= 2;
    }

    const auto dest_comp_count = dest_mask_to_comp_count(dest_mask);
    const std::size_t size_comp = get_data_type_size(op.type);

    if (op.bank == RegisterBank::PREDICATE || op.bank == RegisterBank::INDEX) {
        spv::Id bank_base = *get_reg_bank(params, op.bank);
        if (op.bank == RegisterBank::INDEX) {
            op.num -= 1;
        }
        spv::Id result = b.createLoad(b.createOp(spv::OpAccessChain, b.makePointer(spv::StorageClassPrivate, b.getContainedTypeId(b.getContainedTypeId(b.getTypeId(bank_base)))), { bank_base, b.makeIntConstant(op.num) }), spv::NoPrecision);

        if (!is_float_data_type(op.type) && size_comp < sizeof(int32_t)) {
            spv::Id mask;
            spv::Id type;
            switch (op.type) {
            case DataType::UINT8:
                mask = b.makeUintConstant(0xFF);
                type = b.makeUintType(32);
                break;
            case DataType::INT8:
                mask = b.makeIntConstant(0xFF);
                type = b.makeIntType(32);
                break;
            case DataType::UINT16:
                mask = b.makeUintConstant(0xFFFF);
                type = b.makeUintType(32);
                break;
            default: // DataType::UINT16
                mask = b.makeIntConstant(0xFFFF);
                type = b.makeIntType(32);
                break;
            }
            result = b.createBinOp(spv::OpBitwiseAnd, type, result, mask);
        }

        return result;
    }

    if (op.bank == RegisterBank::IMMEDIATE || !get_reg_bank(params, op.bank)) {
        if (op.bank != RegisterBank::INDEXED1 && op.bank != RegisterBank::INDEXED2) {
            if (dest_comp_count == 1) {
                if (static_cast<int>(op.swizzle[0]) >= static_cast<int>(SwizzleChannel::C_0)) {
                    return get_correspond_constant_with_channel(b, op.swizzle[0]);
                }
            }

            spv::Id constant = spv::NoResult;

            const int imm = (op.bank == RegisterBank::IMMEDIATE) ? op.num : 0;

            if (is_unsigned_integer_data_type(op.type)) {
                constant = b.makeUintConstant(imm);
            } else if (is_signed_integer_data_type(op.type)) {
                constant = b.makeIntConstant(imm);
            } else {
                constant = b.makeFloatConstant(static_cast<float>(imm));
            }

            if (dest_comp_count == 1) {
                return apply_modifiers(b, utils, op.flags, constant);
            }

            std::vector<spv::Id> ops(dest_comp_count, constant);
            spv::Id pass = b.makeCompositeConstant(b.makeVectorType(b.getTypeId(constant), static_cast<int>(dest_comp_count)), ops);

            pass = finalize(b, pass, pass, op.swizzle, b.makeIntConstant(shift_offset), dest_mask);
            return apply_modifiers(b, utils, op.flags, pass);
        }
    }

    spv::Id idx_in_arr_1 = spv::NoResult;
    spv::Id idx_in_arr_2 = spv::NoResult;

    spv::Id finalize_offset = b.makeIntConstant(op.num + shift_offset);
    int indexed_base = 0;
    if (op.bank == RegisterBank::INDEXED1 || op.bank == RegisterBank::INDEXED2) {
        // Decode the info. Usually the number of bits in a INDEXED number is 7.
        // TODO: Fix the assumption
        const Imm2 bank_enc = (op.num >> 5) & 0b11;
        const Imm5 add_off = (op.num & 0b11111) + shift_offset;
        indexed_base = add_off;

        const std::int8_t idx_off = static_cast<int>(op.bank) - static_cast<int>(RegisterBank::INDEXED1);

        switch (bank_enc) {
        case 0: {
            op.bank = RegisterBank::TEMP;
            break;
        }

        case 1: {
            op.bank = RegisterBank::OUTPUT;
            break;
        }

        case 2: {
            op.bank = RegisterBank::PRIMATTR;
            break;
        }

        case 3: {
            op.bank = RegisterBank::SECATTR;
            break;
        }
        }

        spv::Id type_i32 = b.makeIntType(32);

        // Calculate the "at" offset.
        spv::Id idx_reg_val = b.createLoad(b.createOp(spv::OpAccessChain, b.makePointer(spv::StorageClassPrivate, type_i32), { params.indexes, b.makeIntConstant(idx_off) }), spv::NoPrecision);

        // Register indexing uses only the low 16 bits.
        idx_reg_val = b.createBinOp(spv::OpBitwiseAnd, type_i32, idx_reg_val, b.makeIntConstant(0xFFFF));
        if (op.index_scale != 1)
            idx_reg_val = b.createBinOp(spv::OpIMul, type_i32, idx_reg_val, b.makeIntConstant(op.index_scale));
        spv::Id real_idx = b.createBinOp(spv::OpIAdd, type_i32, idx_reg_val, b.makeIntConstant(add_off));
        finalize_offset = real_idx;

        idx_in_arr_1 = b.createBinOp(spv::OpSDiv, type_i32, real_idx, b.makeIntConstant(4));
    }

    const int num_comp_in_single_float = get_packed_component_count(op.type);

    // In here we calculate the highest/lowest offset of component that got written.
    // Starting from the nearest X component.
    int lowest_dest_write_offset = 999; ///< Lowest offset of the component to write.
    int highest_dest_write_offset = -1; ///< Highest offset of the component to write.

    for (int i = 0; i < 4; i++) {
        if (static_cast<int>(op.swizzle[i]) >= static_cast<int>(SwizzleChannel::C_0)) {
            continue;
        }

        const int swizzle_bit = static_cast<int>(op.swizzle[i]) - static_cast<int>(SwizzleChannel::C_X);

        if (dest_mask & (1 << i)) {
            lowest_dest_write_offset = std::min(lowest_dest_write_offset, swizzle_bit);
            highest_dest_write_offset = std::max(highest_dest_write_offset, swizzle_bit);
        }
    }

    if (lowest_dest_write_offset == 999 || highest_dest_write_offset == -1) {
        // This is the default value of the lowest swizzle channel.
        // Which means that no mask is on, all of the loadable ones, are constant swizzle channel.
        // Iterates through all of them and build a composite constant
        std::vector<spv::Id> comps;

        for (int i = 0; i < 4; i++) {
            if (dest_mask & (1 << i)) {
                comps.push_back(get_correspond_constant_with_channel(b, op.swizzle[i]));
            }
        }
        // Create a constant composite
        if (comps.size() == 1) {
            return apply_modifiers(b, utils, op.flags, comps[0]);
        }

        else {
            return apply_modifiers(b, utils, op.flags, b.makeCompositeConstant(b.makeVectorType(type_f32, static_cast<int>(comps.size())), comps));
        }
    }

    // For non-F32 and non-I32 type, we need to make a destination mask to extract necessary F32 components out
    // For example: sa6.xz with DataType = f16
    // Would result at least sa6 and sa7 to be extracted out, since sa6 contains f16 x and y, sa7 contains f16 z and w
    Imm4 extract_mask = dest_mask;
    Swizzle4 extract_swizz = op.swizzle;

    if (size_comp != 4) {
        extract_mask = 0;

        for (int i = lowest_dest_write_offset / num_comp_in_single_float; i <= highest_dest_write_offset / num_comp_in_single_float; i++) {
            // Build up an extract mask
            extract_mask |= (1 << i);
        }

        // Set default swizzle
        // We only need to extract, the unpack will do the swizzling job later.
        extract_swizz = SWIZZLE_CHANNEL_4_DEFAULT;
    }

    spv::Id first_pass = spv::NoResult;
    spv::Id connected_friend = spv::NoResult;
    spv::Id bank_base = *get_reg_bank(params, op.bank);
    spv::Id comp_type = b.getContainedTypeId(b.getContainedTypeId(b.getTypeId(bank_base)));
    comp_type = b.makePointer(spv::StorageClassPrivate, comp_type);

    // May access two float in the arrays to get U8 or F16 components
    // Need to divide it with number of source components that each float can hold
    if (idx_in_arr_1 == spv::NoResult) {
        idx_in_arr_1 = b.makeIntConstant((op.num + shift_offset) >> 2);
    }

    // Do not load an unused vector past the end of the register bank.
    const int last_word_offset = size_comp == 4 ? highest_dest_write_offset : highest_dest_write_offset / num_comp_in_single_float;
    if (b.isConstant(finalize_offset)) {
        idx_in_arr_2 = b.makeIntConstant((op.num + shift_offset + last_word_offset) >> 2);
    } else if (last_word_offset == 0) {
        idx_in_arr_2 = idx_in_arr_1;
    } else {
        const spv::Id type_i32 = b.makeIntType(32);
        const spv::Id last_word = b.createBinOp(spv::OpIAdd, type_i32, finalize_offset, b.makeIntConstant(last_word_offset));
        idx_in_arr_2 = b.createBinOp(spv::OpSDiv, type_i32, last_word, b.makeIntConstant(4));
    }

    const auto load_from_bank = [&]() {
        std::vector<spv::Id> first_pass_operands;
        std::vector<spv::Id> second_pass_operands;

        first_pass_operands.push_back(bank_base);
        second_pass_operands.push_back(bank_base);

        first_pass_operands.push_back(idx_in_arr_1);
        second_pass_operands.push_back(idx_in_arr_2);

        // Do an access chain
        first_pass = b.createOp(spv::OpAccessChain, comp_type, first_pass_operands);
        connected_friend = b.createOp(spv::OpAccessChain, comp_type, second_pass_operands);

        return finalize(b, b.createLoad(first_pass, spv::NoPrecision), b.createLoad(connected_friend, spv::NoPrecision), extract_swizz,
            finalize_offset, extract_mask);
    };

    const bool knows_written = params.block_reg_count && !utils.secattr_written_indexed && utils.written_secattrs.size() <= MAX_INDEXED_WRITTEN;
    const bool from_block = op.bank == RegisterBank::SECATTR && (params.block_reg_count || params.register_block) && !b.isConstant(finalize_offset) && (!utils.secattr_written || knows_written);
    if (from_block && params.register_block) {
        const int component_count = static_cast<int>(dest_mask_to_comp_count(extract_mask));
        const spv::Id loaded = b.createVariable(spv::NoPrecision, spv::StorageClassFunction, make_vector_or_scalar_type(b, type_f32, component_count), "indexed");
        spv::Builder::If block_or_bank(params.has_register_block_constant, spv::SelectionControlMaskNone, b);
        b.createStore(load_indexed_uniforms(b, params, utils, finalize_offset, indexed_base, extract_swizz, extract_mask), loaded);
        block_or_bank.makeBeginElse();
        b.createStore(load_from_bank(), loaded);
        block_or_bank.makeEndIf();
        first_pass = b.createLoad(loaded, spv::NoPrecision);
    } else if (from_block) {
        first_pass = load_indexed_uniforms(b, params, utils, finalize_offset, indexed_base, extract_swizz, extract_mask);
    } else {
        first_pass = load_from_bank();
    }

    if (first_pass == spv::NoResult) {
        return first_pass;
    }

    if (size_comp != 4) {
        // Second pass: Do unpack
        first_pass = unpack(b, utils, features, first_pass, op.type, op.swizzle, dest_mask, 0);
    } else if (op.type == DataType::INT32) {
        first_pass = b.createUnaryOp(spv::OpBitcast, make_vector_or_scalar_type(b, b.makeIntType(32), static_cast<int>(dest_comp_count)), first_pass);
    } else if (op.type == DataType::UINT32) {
        first_pass = b.createUnaryOp(spv::OpBitcast, make_vector_or_scalar_type(b, b.makeUintType(32), static_cast<int>(dest_comp_count)), first_pass);
    }

    if (first_pass == spv::NoResult) {
        return first_pass;
    }

    return apply_modifiers(b, utils, op.flags, first_pass);
}

spv::Id unpack(spv::Builder &b, SpirvUtilFunctions &utils, const FeatureState &features, spv::Id target, const DataType type, Swizzle4 swizz, const Imm4 dest_mask,
    const int offset) {
    if (type == DataType::F32 || target == spv::NoResult) {
        return target;
    }

    spv::Id type_f32 = b.makeFloatType(32);
    std::vector<spv::Id> unpack_results;

    const spv::Id target_type = b.getTypeId(target);
    const std::uint32_t target_comp_count = b.getNumTypeComponents(target_type);

    unpack_results.resize(target_comp_count);

    for (std::size_t i = 0; i < unpack_results.size(); i++) {
        spv::Id extracted = target;

        if (!b.isScalar(target) && !b.isConstant(target)) {
            if (target_comp_count > 1)
                extracted = extract_vector_component(b, type_f32, target, b.makeIntConstant(static_cast<int>(i)));
        }

        unpack_results[i] = unpack_one(b, utils, features, extracted, type);
    }

    return finalize(b, unpack_results[0], unpack_results.size() > 1 ? unpack_results[1] : unpack_results[0],
        swizz, b.makeIntConstant(offset), dest_mask);
}

void store(spv::Builder &b, const SpirvShaderParameters &params, SpirvUtilFunctions &utils, const FeatureState &features, Operand dest,
    spv::Id source, std::uint8_t dest_mask, int off, bool raw_f16_lanes) {
    if (source == spv::NoResult) {
        LOG_WARN("Source invalid");
        return;
    }

    if (raw_f16_lanes)
        dest.type = DataType::UINT16;

    // the bank of an indexed destination is in its number
    if ((dest.bank == RegisterBank::INDEXED1 || dest.bank == RegisterBank::INDEXED2) && ((dest.num >> 5) & 0b11) == 3) {
        utils.secattr_written = true;
        utils.secattr_written_indexed = true;
    } else if (dest.bank == RegisterBank::SECATTR) {
        utils.secattr_written = true;
        for (int i = 0; i < 4; i++) {
            if (dest_mask & (1 << i))
                utils.written_secattrs.insert(dest.num + off + i / get_packed_component_count(dest.type));
        }
    }

    // Check for INDEX bank. INDEX bank are optimized to store an integer
    if (dest.bank == RegisterBank::INDEX || dest.bank == RegisterBank::PREDICATE) {
        spv::Id bank_base = *get_reg_bank(params, dest.bank);

        if (dest.bank == RegisterBank::INDEX) {
            dest.num -= 1;

            // An index register holds a single 32-bit integer, and load() reads it
            // back as a scalar without consulting the mask. A write whose mask
            // covered several components therefore arrives here as a vector, and
            // reinterpreting all of it as one integer is invalid SPIR-V: strict
            // parsers reject the module rather than truncating it. Keep the first
            // component, which is the one load() would have read back.
            if (b.isVector(source))
                source = b.createCompositeExtract(source, b.getContainedTypeId(b.getTypeId(source)), 0);

            if (!b.isIntType(source)) {
                std::vector<spv::Id> ops{ source };
                source = b.createOp(spv::OpBitcast, b.makeIntType(32), ops);
            }

            const bool byte_write = !is_float_data_type(dest.type) && get_data_type_size(dest.type) == 1;
            source = b.createBinOp(spv::OpBitwiseAnd, b.makeIntType(32), source, b.makeIntConstant(byte_write ? 0xFF : 0xFFFF));
        }

        spv::Id var = b.createOp(spv::OpAccessChain, b.makePointer(spv::StorageClassPrivate, b.getContainedTypeId(b.getContainedTypeId(b.getTypeId(bank_base)))), { bank_base, b.makeIntConstant(dest.num) });

        b.createStore(source, var);
        return;
    }

    if (!get_reg_bank(params, dest.bank)) {
        return;
    }
    if (utils.halves.enabled)
        keep_unrounded_halves(b, utils, dest, source, dest_mask, off);

    // If dest has default swizzle, is full-length (all dest component) and starts at a
    // register boundary, translate it to just a createStore
    auto total_comp_source = static_cast<std::uint8_t>(b.getNumComponents(source));

    spv::Id source_elm_type_id = b.getTypeId(source);
    if (b.isVectorType(source_elm_type_id)) {
        source_elm_type_id = b.getContainedTypeId(source_elm_type_id);
    }

    if (is_float_data_type(dest.type) && (b.isIntType(source_elm_type_id) || b.isUintType(source_elm_type_id))) {
        LOG_CRITICAL("Trying to store float to int storage");
        return;
    }

    if (!is_float_data_type(dest.type) && !b.isIntType(source_elm_type_id) && !b.isUintType(source_elm_type_id)) {
        LOG_CRITICAL("Trying to store int to float storage");
        return;
    }

    spv::Id type_f32 = b.makeFloatType(32);

    // FPINTERNAL bank can't pack, always store 32-bit. So bitcast
    if (((dest.bank == RegisterBank::FPINTERNAL) && is_integer_data_type(dest.type))
        || ((dest.bank != RegisterBank::FPINTERNAL) && ((dest.type == DataType::UINT32) || (dest.type == DataType::INT32)))) {
        std::vector<spv::Id> ops{ source };
        spv::Id bitcast_type = utils::make_vector_or_scalar_type(b, type_f32, total_comp_source);

        source = b.createOp(spv::OpBitcast, bitcast_type, ops);
        dest.type = DataType::F32;
    }

    if (dest.bank == RegisterBank::FPINTERNAL) {
        dest.type = DataType::F32;
        dest.num <<= 2;
        off <<= 2;
    }

    const std::size_t size_comp = get_data_type_size(dest.type);

    spv::Id bank_base = *get_reg_bank(params, dest.bank);

    // Element inside an array inside a pointer.
    spv::Id bank_base_elem_type = b.getContainedTypeId(b.getContainedTypeId(b.getTypeId(bank_base)));
    spv::Id comp_type = b.makePointer(spv::StorageClassPrivate, bank_base_elem_type);
    int insert_offset = dest.num + off;
    spv::Id elem = spv::NoResult;

    // Check the nearest avail swizzle
    int nearest_swizz_on = 0;

    for (int i = 0; i < 4; i++) {
        if (dest_mask & (1 << i)) {
            nearest_swizz_on = i;
            break;
        }
    }

    // Floor down to nearest component that a float can hold. We originally want to optimize it to store from the first offset in float unit that writes the data.
    // But for unit size smaller than float, we have to start from the beginning in float unit.
    const int num_comp_in_float = get_packed_component_count(dest.type);
    nearest_swizz_on = nearest_swizz_on / num_comp_in_float * num_comp_in_float;
    // and stop after the last word written: the words after it keep their bits
    int last_swizz_on = nearest_swizz_on;
    for (int i = 3; i >= 0; i--) {
        if (dest_mask & (1 << i)) {
            last_swizz_on = i;
            break;
        }
    }

    if (dest.type != DataType::F32) {
        if (!dest_mask)
            return;

        std::vector<spv::Id> composites;
        spv::Id vec_comp_type = utils::unwrap_type(b, b.getTypeId(source));
        int source_value_taken_count = 0;

        // We need to pack source
        for (auto i = 0; i < last_swizz_on + 1 - nearest_swizz_on; i += num_comp_in_float) {
            // Shuffle to get the type out
            std::vector<spv::Id> ops;
            for (auto j = 0; j < num_comp_in_float; j++) {
                if (dest_mask & (1 << (nearest_swizz_on + i + j))) {
                    if (b.isScalar(source) || total_comp_source == 1) {
                        ops.push_back(source);
                    } else {
                        ops.push_back(extract_vector_component(b, vec_comp_type, source, b.makeIntConstant(std::min(source_value_taken_count++, (int)total_comp_source - 1))));
                    }
                } else if (dest.type == DataType::F16) {
                    ops.push_back(b.makeFloatConstant(0.0f));
                } else {
                    if (elem == spv::NoResult) {
                        // Replace it
                        const int actual_offset_start_to_store = insert_offset + (i + nearest_swizz_on) / num_comp_in_float;
                        elem = b.createOp(spv::OpAccessChain, comp_type, { bank_base, b.makeIntConstant(actual_offset_start_to_store >> 2) });
                        elem = extract_vector_component(b, b.makeFloatType(32), b.createLoad(elem, spv::NoPrecision), b.makeIntConstant(actual_offset_start_to_store % 4));

                        // Extract to f16
                        elem = unpack_one(b, utils, features, elem, dest.type);
                    }

                    ops.push_back(extract_vector_component(b, vec_comp_type, elem, b.makeIntConstant(j)));
                }
            }

            spv::Id result_type = utils::make_vector_or_scalar_type(b, vec_comp_type, static_cast<int>(ops.size()));
            spv::Id result = ops.size() == 1 ? ops[0] : b.createCompositeConstruct(result_type, ops);
            result = pack_one(b, utils, features, result, dest.type);

            if (dest.type == DataType::F16 || raw_f16_lanes) {
                const uint32_t lanes = (dest_mask >> (nearest_swizz_on + i)) & 3;
                if (lanes != 3) {
                    // Unwritten halves may hold integer bits, including half-float NaN encodings.
                    const uint32_t mask = lanes == 1 ? 0xFFFF : 0xFFFF0000;
                    const int offset = insert_offset + (nearest_swizz_on + i) / 2;
                    const spv::Id pointer = b.createOp(spv::OpAccessChain, comp_type, { bank_base, b.makeIntConstant(offset >> 2) });
                    const spv::Id old = extract_vector_component(b, type_f32, b.createLoad(pointer, spv::NoPrecision), b.makeIntConstant(offset % 4));
                    const spv::Id u32 = b.makeUintType(32);
                    const spv::Id kept = b.createBinOp(spv::OpBitwiseAnd, u32, b.createUnaryOp(spv::OpBitcast, u32, old), b.makeUintConstant(~mask));
                    const spv::Id written = b.createBinOp(spv::OpBitwiseAnd, u32, b.createUnaryOp(spv::OpBitcast, u32, result), b.makeUintConstant(mask));
                    result = b.createUnaryOp(spv::OpBitcast, type_f32, b.createBinOp(spv::OpBitwiseOr, u32, kept, written));
                }
            }

            composites.push_back(result);

            elem = spv::NoResult;
        }

        if (composites.size() == 1) {
            // A single package
            source = composites[0];
            total_comp_source = 1;
        } else {
            spv::Id final_composite_type = b.makeVectorType(type_f32, static_cast<int>(composites.size()));

            // Composite a new vector
            source = b.createCompositeConstruct(final_composite_type, composites);
            total_comp_source = static_cast<std::uint8_t>(composites.size());
        }

        // Replace it with a full mask, since we have already pre-process this into storable F32
        dest_mask = 0b1111;
    }

    // Now we do store!
    if (total_comp_source == 1) {
        insert_offset += nearest_swizz_on / get_packed_component_count(dest.type);
        elem = b.createOp(spv::OpAccessChain, comp_type, { bank_base, b.makeIntConstant(insert_offset >> 2) });
        spv::Id inserted = insert_vector_component(b, bank_base_elem_type, b.createLoad(elem, spv::NoPrecision), source, b.makeIntConstant(insert_offset % 4));

        b.createStore(inserted, elem);
        return;
    }

    if (total_comp_source == 4 && dest_mask == 0b1111 && insert_offset % 4 == 0) {
        // Store directly
        elem = b.createOp(spv::OpAccessChain, comp_type, { bank_base, b.makeIntConstant(insert_offset >> 2) });
        b.createStore(source, elem);
        return;
    }

    std::vector<spv::IdImmediate> ops;

    // The provided source are stored in continuous order, however the dest mask may not be the same
    const int total_elem_to_copy_first_vec = std::min<int>(4 - (insert_offset % 4), total_comp_source);
    std::uint32_t dest_comp_stored_so_far = 0;

    elem = b.createOp(spv::OpAccessChain, comp_type, { bank_base, b.makeIntConstant((insert_offset) >> 2) });

    ops.emplace_back(true, b.createLoad(elem, spv::NoPrecision));
    ops.emplace_back(true, source);

    for (auto i = 0; i < insert_offset % 4; i++) {
        ops.emplace_back(false, i);
    }

    for (auto i = insert_offset % 4; i < 4; i++) {
        if ((dest_comp_stored_so_far < total_comp_source) && (dest_mask & (1 << (i - (insert_offset % 4))))) {
            ops.emplace_back(false, 4 + (dest_comp_stored_so_far++));
        } else {
            ops.emplace_back(false, i);
        }
    }

    spv::Id shuffled = b.createOp(spv::OpVectorShuffle, b.makeVectorType(type_f32, 4), ops);
    b.createStore(shuffled, elem);

    // Check if there's leftover to be stored to next vec4 element.
    if ((insert_offset % 4) + total_comp_source > 4) {
        ops.clear();
        const int total_elem_left = ((insert_offset % 4) + total_comp_source) - 4;

        elem = b.createOp(spv::OpAccessChain, comp_type, { bank_base, b.makeIntConstant((insert_offset + 3) >> 2) });

        // Do an access chain
        ops.emplace_back(true, b.createLoad(elem, spv::NoPrecision));
        ops.emplace_back(true, source);

        // Start taking value that specified in the mask
        for (auto i = 0; i < total_elem_left; i++) {
            if ((dest_comp_stored_so_far < total_comp_source) && (dest_mask & (1 << (total_elem_to_copy_first_vec + i)))) {
                ops.emplace_back(false, 4 + (dest_comp_stored_so_far++));
            } else {
                ops.emplace_back(false, i);
            }
        }

        for (auto i = total_elem_left; i < 4; i++) {
            ops.emplace_back(false, i);
        }

        spv::Id shuffled = b.createOp(spv::OpVectorShuffle, bank_base_elem_type, ops);
        b.createStore(shuffled, elem);
    }
}

spv::Id make_vector_or_scalar_type(spv::Builder &b, spv::Id component, int size) {
    if (size == 1) {
        return component;
    }
    return b.makeVectorType(component, size);
}

spv::Id extract_vector_component(spv::Builder &b, spv::Id type, spv::Id vector, spv::Id index) {
    if (!b.isScalar(vector) && b.isConstantScalar(index)) {
        const unsigned component = b.getConstantScalar(index);
        if (component < static_cast<unsigned>(b.getNumComponents(vector)))
            return b.createCompositeExtract(vector, type, component);
    }
    return b.createBinOp(spv::OpVectorExtractDynamic, type, vector, index);
}

spv::Id insert_vector_component(spv::Builder &b, spv::Id type, spv::Id vector, spv::Id component, spv::Id index) {
    if (!b.isScalar(vector) && b.isConstantScalar(index)) {
        const unsigned destination = b.getConstantScalar(index);
        if (destination < static_cast<unsigned>(b.getNumComponents(vector)))
            return b.createCompositeInsert(component, vector, type, destination);
    }
    return b.createTriOp(spv::OpVectorInsertDynamic, type, vector, component, index);
}

spv::Id unwrap_type(spv::Builder &b, spv::Id type) {
    if (b.isVectorType(type)) {
        return b.getContainedTypeId(type);
    }
    return type;
}

static float get_int_normalize_range_constants(DataType type) {
    switch (type) {
    case DataType::UINT8:
        return 255.0f;
    case DataType::INT8:
        return 127.0f;
    case DataType::C10:
        // signed 10-bit, with a range of [-2, 2]
        return 255.0f;
    case DataType::UINT16:
        return 65535.0f;
    case DataType::INT16:
        return 32767.0f;
    case DataType::UINT32:
        return 4294967295.0f;
    case DataType::INT32:
        return 2147483647.0f;
    default:
        assert(false);
        return 0.0f;
    }
}

spv::Id convert_to_float(spv::Builder &b, const SpirvUtilFunctions &utils, spv::Id opr, DataType type, bool normal) {
    const auto spv_type = unwrap_type(b, b.getTypeId(opr));
    const auto comp_count = b.isVector(opr) ? b.getNumComponents(opr) : 1;
    const auto target_type = b.isVector(opr) ? b.makeVectorType(b.makeFloatType(32), comp_count) : b.makeFloatType(32);
    assert(b.isIntType(spv_type) || b.isUintType(spv_type));

    const auto is_sint = b.isIntType(spv_type);

    if (is_sint) {
        opr = b.createUnaryOp(spv::OpConvertSToF, target_type, opr);
    } else {
        opr = b.createUnaryOp(spv::OpConvertUToF, target_type, opr);
    }

    if (normal) {
        const float normalizer = b.makeFloatConstant(get_int_normalize_range_constants(type));
        const spv::Id normalizer_vec = create_constant_vector_or_scalar(b, normalizer, comp_count);

        opr = b.createBinOp(spv::OpFDiv, target_type, opr, normalizer_vec);
        if (is_sint) {
            // opr = max(-1.0f, opr) (or -2.0f for fx10)
            float lower_bound = type == DataType::C10 ? -2.f : -1.f;
            const spv::Id minus1 = create_constant_vector_or_scalar(b, b.makeFloatConstant(lower_bound), comp_count);
            opr = b.createBuiltinCall(target_type, utils.std_builtins, GLSLstd450FMax, { opr, minus1 });
        }
    }
    return opr;
}

spv::Id convert_to_int(spv::Builder &b, const SpirvUtilFunctions &utils, spv::Id opr, DataType type, bool normal) {
    const auto opr_type = b.getTypeId(opr);
    assert(b.isFloatType(unwrap_type(b, b.getTypeId(opr))));

    const auto comp_count = b.isVector(opr) ? b.getNumComponents(opr) : 1;
    const auto is_uint = is_unsigned_integer_data_type(type);
    const auto target_comp_type = is_uint ? b.makeUintType(32) : b.makeIntType(32);
    const auto target_type = b.isVector(opr) ? b.makeVectorType(target_comp_type, comp_count) : target_comp_type;

    if (normal) {
        const float constant_range = get_int_normalize_range_constants(type);
        const spv::Id normalizer = b.makeFloatConstant(constant_range);
        const auto normalizer_vec = create_constant_vector_or_scalar(b, normalizer, comp_count);
        const bool is_fx10 = type == DataType::C10; // fx10 range is [-2,2]
        const auto range_begin_vec = create_constant_vector_or_scalar(b, b.makeFloatConstant(is_uint ? 0.f : (is_fx10 ? -2.f : -1.f)), comp_count);
        const auto range_end_vec = create_constant_vector_or_scalar(b, b.makeFloatConstant(is_fx10 ? 2.f : 1.f), comp_count);

        // opr = round(clamp(opr * norm), -1, 1)
        opr = b.createBuiltinCall(opr_type, utils.std_builtins, GLSLstd450FClamp, { opr, range_begin_vec, range_end_vec });
        opr = b.createBinOp(spv::OpFMul, opr_type, opr, normalizer_vec);
        opr = b.createBuiltinCall(opr_type, utils.std_builtins, GLSLstd450Round, { opr });
    } else {
        // An unscaled conversion of a value outside the destination's range wrapped through the
        // field instead of saturating, so bound the operand first.
        float lo = 0.0f;
        float hi = 0.0f;
        switch (type) {
        case DataType::UINT8:
            hi = 255.0f;
            break;
        case DataType::INT8:
            lo = -128.0f;
            hi = 127.0f;
            break;
        case DataType::UINT16:
            hi = 65535.0f;
            break;
        case DataType::INT16:
            lo = -32768.0f;
            hi = 32767.0f;
            break;
        case DataType::UINT32:
            hi = 4294967295.0f;
            break;
        case DataType::INT32:
            lo = -2147483648.0f;
            hi = 2147483647.0f;
            break;
        default:
            break;
        }
        if (lo != hi) {
            const auto lower = create_constant_vector_or_scalar(b, b.makeFloatConstant(lo), comp_count);
            const auto upper = create_constant_vector_or_scalar(b, b.makeFloatConstant(hi), comp_count);
            const spv::Id value = opr;
            opr = b.createBuiltinCall(opr_type, utils.std_builtins, GLSLstd450FClamp, { opr, lower, upper });
            if (!is_uint) {
                // The clamp turns NaN into the lower bound, it converts to 0.
                const spv::Id is_nan = b.createUnaryOp(spv::OpIsNan, make_vector_or_scalar_type(b, b.makeBoolType(), comp_count), value);
                const spv::Id zero = create_constant_vector_or_scalar(b, b.makeFloatConstant(0.0f), comp_count);
                opr = b.createTriOp(spv::OpSelect, opr_type, is_nan, zero, opr);
            }
        }
    }

    if (!is_uint) {
        opr = b.createUnaryOp(spv::OpConvertFToS, target_type, opr);
    } else {
        opr = b.createUnaryOp(spv::OpConvertFToU, target_type, opr);
    }

    return opr;
}

spv::Id add_uvec2_uint(spv::Builder &b, spv::Id vec, spv::Id to_add) {
    if (b.isConstant(to_add) && b.getConstantScalar(to_add) == 0)
        return vec;

    const spv::Id u32 = b.makeUintType(32);
    const spv::Id uvec2 = b.makeVectorType(u32, 2);
    const spv::Id add_result_type = b.makeStructResultType(u32, u32);

    if (!b.isUintType(b.getTypeId(to_add)))
        // convert i32 to u32
        to_add = b.createUnaryOp(spv::OpBitcast, u32, to_add);

    // add to_add to the lower part of vec then add the carry to the upper part of vec
    // something like this
    // uint carry;
    // vec.x = uaddCarry(vec.x, to_add, carry);
    // vec.y += carry;
    spv::Id lower = b.createCompositeExtract(vec, u32, 0);
    spv::Id lower_add = b.createBinOp(spv::OpIAddCarry, add_result_type, lower, to_add);
    spv::Id carry = b.createCompositeExtract(lower_add, u32, 1);
    spv::Id upper = b.createCompositeExtract(vec, u32, 1);
    upper = b.createBinOp(spv::OpIAdd, u32, upper, carry);
    lower = b.createCompositeExtract(lower_add, u32, 0);
    return b.createCompositeConstruct(uvec2, { lower, upper });
}

spv::Id add_uvec2_int(spv::Builder &b, spv::Id vec, spv::Id to_add_signed) {
    if (b.isConstant(to_add_signed) && b.getConstantScalar(to_add_signed) == 0)
        return vec;

    const spv::Id u32 = b.makeUintType(32);
    const spv::Id i32 = b.makeIntType(32);
    const spv::Id uvec2 = b.makeVectorType(u32, 2);
    const spv::Id add_result_type = b.makeStructResultType(u32, u32);

    spv::Id to_add_i = b.isUintType(b.getTypeId(to_add_signed))
        ? b.createUnaryOp(spv::OpBitcast, i32, to_add_signed)
        : to_add_signed;
    // Sign-extend the offset into the upper word along with the carry.
    spv::Id sign = b.createBinOp(spv::OpShiftRightArithmetic, i32, to_add_i, b.makeIntConstant(31));
    sign = b.createUnaryOp(spv::OpBitcast, u32, sign);
    const spv::Id to_add = b.createUnaryOp(spv::OpBitcast, u32, to_add_i);

    spv::Id lower = b.createCompositeExtract(vec, u32, 0);
    const spv::Id lower_add = b.createBinOp(spv::OpIAddCarry, add_result_type, lower, to_add);
    const spv::Id carry = b.createCompositeExtract(lower_add, u32, 1);
    spv::Id upper = b.createCompositeExtract(vec, u32, 1);
    upper = b.createBinOp(spv::OpIAdd, u32, upper, carry);
    upper = b.createBinOp(spv::OpIAdd, u32, upper, sign);
    lower = b.createCompositeExtract(lower_add, u32, 0);
    return b.createCompositeConstruct(uvec2, { lower, upper });
}

} // namespace shader::usse::utils
