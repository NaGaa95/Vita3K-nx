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

#include <module/module.h>

#include <kernel/state.h>

enum SceNpErrorCode : uint32_t {
    SCE_NP_ERROR_SIGNED_OUT = 0x80550006,
};

// Guessed: the NP commerce2 error range is 0x80551xxx and games only check for a negative result
enum SceNpCommerce2ErrorCode : uint32_t {
    SCE_NP_COMMERCE2_ERROR_INVALID_ARGUMENT = 0x80551003,
};

EXPORT(int, sceNpCommerce2AbortReq) {
    return UNIMPLEMENTED();
}

// Games create a commerce context while going online and treat a context id of 0 as a failure:
// LittleBigPlanet PS Vita then counts its whole online connection as failed and greys out the
// online menus. There is no store to talk to, but the context itself is handed out.
EXPORT(int, sceNpCommerce2CreateCtx, SceUInt32 version, SceUInt32 *ctx_id) {
    if (!ctx_id)
        return SCE_NP_COMMERCE2_ERROR_INVALID_ARGUMENT;
    STUBBED("Ever increasing ctx id");
    *ctx_id = emuenv.kernel.get_next_uid();
    return 0;
}

EXPORT(int, sceNpCommerce2CreateSessionCreateReq) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommerce2CreateSessionGetResult) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2CreateSessionStart) {
    // Without a PSN server no session can be created; failing here keeps games from reading unfilled results.
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2DestroyCtx, SceUInt32 ctx_id) {
    return 0;
}

EXPORT(int, sceNpCommerce2DestroyGetCategoryContentsResult) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommerce2DestroyGetProductInfoListResult) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommerce2DestroyGetProductInfoResult) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommerce2DestroyReq) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommerce2GetCategoryContentsCreateReq) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommerce2GetCategoryContentsGetResult) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetCategoryContentsStart) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetCategoryInfo) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetCategoryInfoFromContentInfo) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetContentInfo) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetContentRatingDescriptor) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetContentRatingInfoFromCategoryInfo) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetContentRatingInfoFromGameProductInfo) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetGameProductInfo) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetGameProductInfoFromContentInfo) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetGameProductInfoFromGetProductInfoListResult) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetGameSkuInfoFromGameProductInfo) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetPrice) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetProductInfoCreateReq) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommerce2GetProductInfoGetResult) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetProductInfoListCreateReq) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommerce2GetProductInfoListGetResult) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetProductInfoListStart) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetProductInfoStart) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetSessionInfo) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2GetShortfallOfLibhttpPool) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommerce2GetShortfallOfLibsslPool) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommerce2HidePsStoreIcon) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommerce2Init) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommerce2InitGetCategoryContentsResult) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2InitGetProductInfoListResult) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2InitGetProductInfoResult) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2ShowPsStoreIcon) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommerce2StartEmptyStoreCheck) {
    STUBBED("No PSN store available");
    return RET_ERROR(SCE_NP_ERROR_SIGNED_OUT);
}

EXPORT(int, sceNpCommerce2StopEmptyStoreCheck) {
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpCommerce2Term) {
    return UNIMPLEMENTED();
}
