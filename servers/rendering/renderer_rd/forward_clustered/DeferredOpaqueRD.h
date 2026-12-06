/**************************************************************************/
/*  DeferredOpaqueRD.h                                                    */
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

#pragma once

#include "servers/rendering/renderer_rd/pipeline_cache_rd.h"
#include "servers/rendering/renderer_rd/shaders/forward_clustered/deferred_lighting.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_buffers_rd.h"

namespace RendererRD {

class DeferredOpaqueRD final {
public:
	struct Lights {
		RID ridOmni;
		RID ridSpot;
		RID ridDirectional;
		RID ridShadowSampler;
		RID ridPositionalAtlas;
		RID ridDirectionalAtlas;
		RID ridContactShadows;
		RID ridRadiance;
		RID ridRadianceSampler;
		RID ridReflectionBuffer;
		RID ridReflectionAtlas;
		RID ridSsrColor;
		RID ridSsrMip;
		uint32_t nMaxRoughnessLod = 0;
		bool bRadianceArray = false;
		bool bUseEnvironment = false;
		bool bUseReflectionProbes = false;
		bool bSingleReflectionProbe = false;
		bool bUseDepthFog = false;
		uint32_t nOmniCount = 0;
		uint32_t nSpotCount = 0;
		bool bSimpleOmniSources = true;
		uint32_t nPackedShadowSamples = 0;
		bool bPlainOmni = false;
		bool bDirectionalSoftShadows = false;
		bool bSingleDirectional = false;
	};

	struct Frame {
		RID ridGeometryFramebuffer;
		RID ridHdrFramebuffer;
		RID ridLightingPipeline;
		RID arrUniformSets[3];
	};

	bool Prepare(const Ref<RenderSceneBuffersRD> &refBuffers, RID ridSceneUbo, RID ridImplementationUbo,
			const Lights &stLights, RID ridDfg, RID ridCluster, RID ridVelocity, RID ridScreenAo, Frame &out_stFrame);
	void DrawLighting(const Frame &stFrame, const Rect2i &stRegion, bool bLoadColor, const Color &stClearColor);
	~DeferredOpaqueRD();

private:
	DeferredLightingShaderRD stShader;
	PipelineCacheRD arrPipelines[4];
	uint32_t arrCachedShadowSamples[2] = { UINT32_MAX, UINT32_MAX };
	RID ridVersion;
	bool bFormatsChecked = false;
	bool bFormatsSupported = false;
	bool IsDeviceSupported();
};

} // namespace RendererRD
