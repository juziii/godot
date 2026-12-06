/**************************************************************************/
/*  DeferredOpaqueRD.cpp                                                  */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "DeferredOpaqueRD.h"

#include "core/config/project_settings.h"
#include "core/string/ustring.h"
#include "servers/rendering/renderer_rd/framebuffer_cache_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/light_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"
#include "servers/rendering/renderer_scene_render.h"

namespace RendererRD {

namespace {

constexpr RD::DataFormat ATTACHMENT_FORMATS[] = {
	RD::DATA_FORMAT_R32G32B32A32_SFLOAT, RD::DATA_FORMAT_R32G32_SFLOAT,
	RD::DATA_FORMAT_R16G16B16A16_UNORM, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, RD::DATA_FORMAT_R32G32_UINT
};

constexpr uint32_t ATTACHMENT_USAGE = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;

} // namespace

bool DeferredOpaqueRD::IsDeviceSupported() {
	if (bFormatsChecked) {
		return bFormatsSupported;
	}
	bFormatsChecked = true;
	RD *pDevice = RD::get_singleton();
	if (pDevice->limit_get(RD::LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS) < 5) {
		return false;
	}
	for (RD::DataFormat eFormat : ATTACHMENT_FORMATS) {
		if (!pDevice->texture_is_format_supported_for_usage(eFormat, ATTACHMENT_USAGE)) {
			return false;
		}
	}
	bFormatsSupported = true;
	return true;
}

bool DeferredOpaqueRD::Prepare(const Ref<RenderSceneBuffersRD> &refBuffers, RID ridSceneUbo, RID ridImplementationUbo,
		const Lights &stLights, RID ridDfg, RID ridCluster, RID ridVelocity, RID ridScreenAo, Frame &out_stFrame) {
	if (!IsDeviceSupported() || refBuffers.is_null() || refBuffers->get_view_count() != 1 ||
			ridSceneUbo.is_null() || ridImplementationUbo.is_null() || stLights.ridOmni.is_null() || ridDfg.is_null() || ridCluster.is_null() ||
			(!stLights.bPlainOmni && (stLights.ridSpot.is_null() || stLights.ridDirectional.is_null() || stLights.ridShadowSampler.is_null()))) {
		return false;
	}
	const uint32_t nVariant = (stLights.bPlainOmni ? 0u : 1u) + (stLights.bUseEnvironment ? 2u : 0u);
	RD *pDevice = RD::get_singleton();
	if (stLights.bUseReflectionProbes) {
		if (stLights.ridReflectionBuffer.is_null() || !pDevice->texture_is_valid(stLights.ridReflectionAtlas)) {
			return false;
		}
		const RD::TextureFormat stAtlasFormat = pDevice->texture_get_format(stLights.ridReflectionAtlas);
		if (stAtlasFormat.texture_type != RD::TEXTURE_TYPE_2D_ARRAY || !(stAtlasFormat.usage_bits & RD::TEXTURE_USAGE_SAMPLING_BIT)) {
			return false;
		}
	}
	if (stLights.ridSsrMip.is_valid() && stLights.ridSsrColor.is_null()) {
		return false;
	}
	const Size2i stInternalSize = refBuffers->get_internal_size();
	for (RID ridTexture : { stLights.ridSsrColor, stLights.ridSsrMip }) {
		if (ridTexture.is_null()) {
			continue;
		}
		if (!pDevice->texture_is_valid(ridTexture)) {
			return false;
		}
		const RD::TextureFormat stFormat = pDevice->texture_get_format(ridTexture);
		if (stFormat.texture_type != RD::TEXTURE_TYPE_2D || stFormat.array_layers != 1 ||
				stFormat.samples != RD::TEXTURE_SAMPLES_1 || Size2i(stFormat.width, stFormat.height) != stInternalSize ||
				!(stFormat.usage_bits & RD::TEXTURE_USAGE_SAMPLING_BIT) ||
				(ridTexture == stLights.ridSsrMip && stFormat.format != RD::DATA_FORMAT_R8_UNORM)) {
			return false;
		}
	}
	if (ridVersion.is_null()) {
		String strDefines = "\n#define MAX_DIRECTIONAL_LIGHT_DATA_STRUCTS " + itos(RendererSceneRender::MAX_DIRECTIONAL_LIGHTS) + "\n";
		if (GLOBAL_GET("rendering/lights_and_shadows/multi_bounce_occlusion/enabled")) {
			strDefines += "\n#define MULTI_BOUNCE_OCCLUSION_ENABLED\n";
		}
		if (!bool(GLOBAL_GET("rendering/reflections/specular_occlusion/enabled"))) {
			strDefines += "\n#define SPECULAR_OCCLUSION_DISABLED\n";
		}
		strDefines += "\n#define MAX_ROUGHNESS_LOD " + itos(stLights.nMaxRoughnessLod) + ".0\n";
		if (stLights.bRadianceArray) {
			strDefines += "\n#define USE_RADIANCE_OCTMAP_ARRAY\n";
		}
		stShader.initialize(Vector<String>({ "\n#define DEFERRED_OMNI_ONLY\n", "",
									"\n#define DEFERRED_ENVIRONMENT\n#define DEFERRED_OMNI_ONLY\n", "\n#define DEFERRED_ENVIRONMENT\n" }),
				strDefines);
		ridVersion = stShader.version_create();
		for (uint32_t nIndex = 0; nIndex < 4; ++nIndex) {
			const RID ridVariant = stShader.version_get_shader(ridVersion, nIndex);
			if (ridVariant.is_valid()) {
				RD::PipelineColorBlendState stBlend;
				stBlend.attachments.push_back(RD::PipelineColorBlendState::Attachment());
				arrPipelines[nIndex].setup(ridVariant, RD::RENDER_PRIMITIVE_TRIANGLES, RD::PipelineRasterizationState(), RD::PipelineMultisampleState(),
						RD::PipelineDepthStencilState(), stBlend);
			}
		}
	}
	RID ridShader = stShader.version_get_shader(ridVersion, nVariant);
	if (ridShader.is_null()) {
		return false;
	}

	RID ridDepth = refBuffers->get_depth_texture(0);
	RID ridHdr = refBuffers->get_internal_texture(0);
	if (ridDepth.is_null() || ridHdr.is_null() || !(pDevice->texture_get_format(ridDepth).usage_bits & RD::TEXTURE_USAGE_SAMPLING_BIT)) {
		return false;
	}
	const StringName snContext = SNAME("deferred_opaque");
	const StringName arrNames[] = { SNAME("albedo_specular"), SNAME("normal"), SNAME("surface"), SNAME("emission"), SNAME("instance") };
	RID arrTextures[5];
	LocalVector<RD::Uniform> arrTextureUniforms;
	for (uint32_t nIndex = 0; nIndex < 5; ++nIndex) {
		arrTextures[nIndex] = refBuffers->create_texture(snContext, arrNames[nIndex], ATTACHMENT_FORMATS[nIndex], ATTACHMENT_USAGE);
		if (arrTextures[nIndex].is_null()) {
			refBuffers->clear_context(snContext);
			return false;
		}
		arrTextureUniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, nIndex, arrTextures[nIndex]));
	}
	arrTextureUniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 5, ridDepth));
	if (stLights.bUseEnvironment) {
		if (stLights.ridRadiance.is_null() || stLights.ridRadianceSampler.is_null()) {
			return false;
		}
		arrTextureUniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 6, stLights.ridRadiance));
		arrTextureUniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 7, stLights.ridRadianceSampler));
	}

	FramebufferCacheRD *pFrames = FramebufferCacheRD::get_singleton();
	Frame stCandidate;
	if (ridVelocity.is_valid()) {
		if (pDevice->limit_get(RD::LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS) < 6) {
			return false;
		}
		stCandidate.ridGeometryFramebuffer = pFrames->get_cache(arrTextures[0], arrTextures[1], arrTextures[2], arrTextures[3], arrTextures[4], ridVelocity, ridDepth);
	} else {
		stCandidate.ridGeometryFramebuffer = pFrames->get_cache(arrTextures[0], arrTextures[1], arrTextures[2], arrTextures[3], arrTextures[4], ridDepth);
	}
	stCandidate.ridHdrFramebuffer = pFrames->get_cache(ridHdr);
	if (stCandidate.ridGeometryFramebuffer.is_null() || stCandidate.ridHdrFramebuffer.is_null()) {
		refBuffers->clear_context(snContext);
		return false;
	}

	// Match the baked light lists. The compiler can remove entire unused atlas
	// lookups and shadow code paths even when a sun casts a shadow in this view.
	uint32_t nSpecialization = stLights.bSimpleOmniSources && stLights.nOmniCount == 1 ? 1u : 0u;
	nSpecialization |= stLights.bUseReflectionProbes ? 1u << 9 : 0u;
	nSpecialization |= stLights.bUseReflectionProbes && stLights.bSingleReflectionProbe ? 1u << 10 : 0u;
	if (stLights.bUseEnvironment && stLights.bUseDepthFog) {
		nSpecialization |= 1u << 7;
	}
	if (!stLights.bPlainOmni) {
		// Only the upper 24 bits encode the four renderer-wide sample counts.
		const uint32_t nShadowSamples = stLights.nPackedShadowSamples & 0xffffff00u;
		if (arrCachedShadowSamples[nVariant / 2] != nShadowSamples) {
			RD::PipelineSpecializationConstant stSamples;
			stSamples.constant_id = 8;
			stSamples.type = RD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_INT;
			stSamples.int_value = nShadowSamples;
			arrPipelines[nVariant].update_specialization_constants({ stSamples });
			arrCachedShadowSamples[nVariant / 2] = nShadowSamples;
		}
		nSpecialization |= stLights.bDirectionalSoftShadows ? 2u : 0u;
		nSpecialization |= stLights.ridContactShadows.is_valid() ? 32u : 0u;
		nSpecialization |= stLights.bSingleDirectional ? 64u : 0u;
		nSpecialization |= stLights.nOmniCount == 0 ? 4u : 0u;
		nSpecialization |= stLights.nSpotCount == 0 ? 8u : 0u;
		nSpecialization |= stLights.bSimpleOmniSources && stLights.nOmniCount > 0 ? 16u : 0u;
	}
	stCandidate.ridLightingPipeline = arrPipelines[nVariant].get_render_pipeline(RD::INVALID_ID,
			pDevice->framebuffer_get_format(stCandidate.ridHdrFramebuffer), false, 0, nSpecialization);
	MaterialStorage *pMaterials = MaterialStorage::get_singleton();
	RID ridNearest = pMaterials->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	RID ridLinear = pMaterials->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	const RID ridReflectionSampler = pMaterials->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	UniformSetCacheRD *pSets = UniformSetCacheRD::get_singleton();
	const RID ridAoTexture = ridScreenAo.is_valid() ? ridScreenAo : TextureStorage::get_singleton()->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_WHITE);
	const RID ridReflectionBuffer = stLights.bUseReflectionProbes ? stLights.ridReflectionBuffer : LightStorage::get_singleton()->get_reflection_probe_buffer();
	const RID ridReflectionAtlas = stLights.bUseReflectionProbes ? stLights.ridReflectionAtlas : TextureStorage::get_singleton()->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK);
	const RID ridDefaultSsr = TextureStorage::get_singleton()->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
	const RID ridSsrColor = stLights.ridSsrColor.is_valid() ? stLights.ridSsrColor : ridDefaultSsr;
	const RID ridSsrMip = stLights.ridSsrMip.is_valid() ? stLights.ridSsrMip : ridDefaultSsr;
	if (!stLights.bPlainOmni) {
		const RID ridContactShadows = stLights.ridContactShadows.is_valid() ? stLights.ridContactShadows : TextureStorage::get_singleton()->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK);
		const RID ridDefaultDepth = TextureStorage::get_singleton()->texture_rd_get_default(TextureStorage::DEFAULT_RD_TEXTURE_DEPTH);
		const RID ridPositionalAtlas = stLights.ridPositionalAtlas.is_valid() ? stLights.ridPositionalAtlas : ridDefaultDepth;
		const RID ridDirectionalAtlas = stLights.ridDirectionalAtlas.is_valid() ? stLights.ridDirectionalAtlas : ridDefaultDepth;
		stCandidate.arrUniformSets[0] = pSets->get_cache(ridShader, 0,
				RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 2, stLights.ridShadowSampler),
				RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, stLights.ridOmni),
				RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, stLights.ridSpot),
				RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6, ridReflectionBuffer),
				RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 7, stLights.ridDirectional),
				RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 17, ridDfg));
		stCandidate.arrUniformSets[1] = pSets->get_cache(ridShader, 1,
				RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, ridSceneUbo), RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 1, ridImplementationUbo),
				RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 4, ridReflectionAtlas),
				RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 5, ridPositionalAtlas), RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 6, ridDirectionalAtlas),
				RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 37, ridContactShadows),
				RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 27, ridAoTexture),
				RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 35, ridSsrColor), RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 36, ridSsrMip),
				RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 9, ridCluster),
				RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 12, ridNearest), RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 13, ridLinear),
				RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 14, ridReflectionSampler));
	} else {
		stCandidate.arrUniformSets[0] = pSets->get_cache(ridShader, 0,
				RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, stLights.ridOmni), RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6, ridReflectionBuffer),
				RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 17, ridDfg));
		stCandidate.arrUniformSets[1] = pSets->get_cache(ridShader, 1,
				RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, ridSceneUbo), RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 1, ridImplementationUbo),
				RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 4, ridReflectionAtlas),
				RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 27, ridAoTexture),
				RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 35, ridSsrColor), RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 36, ridSsrMip),
				RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 9, ridCluster),
				RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 12, ridNearest), RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 13, ridLinear),
				RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 14, ridReflectionSampler));
	}
	stCandidate.arrUniformSets[2] = pSets->get_cache_vec(ridShader, 2, arrTextureUniforms);
	if (stCandidate.ridLightingPipeline.is_null() || stCandidate.arrUniformSets[0].is_null() ||
			stCandidate.arrUniformSets[1].is_null() || stCandidate.arrUniformSets[2].is_null()) {
		refBuffers->clear_context(snContext);
		return false;
	}
	out_stFrame = stCandidate;
	return true;
}

void DeferredOpaqueRD::DrawLighting(const Frame &stFrame, const Rect2i &stRegion, bool bLoadColor, const Color &stClearColor) {
	RD *pDevice = RD::get_singleton();
	Vector<Color> arrClear;
	if (!bLoadColor) {
		arrClear.push_back(stClearColor);
	}
	RD::DrawListID nList = pDevice->draw_list_begin(stFrame.ridHdrFramebuffer, bLoadColor ? RD::DRAW_DEFAULT_ALL : RD::DRAW_CLEAR_COLOR_ALL, arrClear, 0.0f, 0, stRegion);
	pDevice->draw_list_bind_render_pipeline(nList, stFrame.ridLightingPipeline);
	for (uint32_t nSet = 0; nSet < 3; ++nSet) {
		pDevice->draw_list_bind_uniform_set(nList, stFrame.arrUniformSets[nSet], nSet);
	}
	pDevice->draw_list_draw(nList, false, 1, 3);
	pDevice->draw_list_end();
}

DeferredOpaqueRD::~DeferredOpaqueRD() {
	if (ridVersion.is_valid()) {
		for (PipelineCacheRD &stPipeline : arrPipelines) {
			stPipeline.clear();
		}
		stShader.version_free(ridVersion);
	}
}

} // namespace RendererRD
