# CZ stochastic local lights prototype

This is an opt-in, original Forward+ prototype. It follows the sample → visibility → shade ordering in [Epic's documentation](https://dev.epicgames.com/documentation/en-us/unreal-engine/megalights-in-unreal-engine) and [Epic's public SIGGRAPH presentation](https://advances.realtimerendering.com/s2025/content/MegaLights_Stochastic_Direct_Lighting_2025.pdf). It does not contain Unreal Engine source or claim source parity.

- Set `rendering/lights_and_shadows/megalights/samples` to 1–4, then restart. 0 is the default and selects the exact path. Small clusters whose candidate count fits the budget also take the exact path.
- The Forward+ bit masks give uniform proposals across point, spot and area candidates. Each shading slot takes four proposals. An inexpensive positive estimate of unshadowed influence resamples one of them. Layer/baked rejects have zero influence but still count in the original proposal distribution.
- For proposal population `N`, weights `w_j` and selected weight `w`, the selected light's existing direct diffuse/specular response is multiplied by `N * sum(w_j) / (4 * w)`. Average the independent slots. Conditional on a batch, the expectation is the mean of the four proposals times N. No visibility estimate biases the sampling distribution.
- Visibility and shading for accepted samples use the existing Godot local-light shaders and shadow atlas, not Unreal's VSM or ray pipeline. The budget caps visibility/BRDF evaluation slots, **not** shadow-map creation, cluster mask traversal or total frame cost. Directional lights, transparent and custom light paths, shadow-to-opacity materials, baked GI, fog work, XR/probes and NVIDIA's separate path-traced renderer aren't replaced.
- Samples change with frame number. Existing Godot TAA may hide some variance, but it is not a direct-light denoiser. This prototype does not implement UE-specific visibility history, screen/HWRT traversal, or spatial/temporal reconstruction of a separate direct-light buffer.

## Reproduce

Copy this directory to a writable project, and launch with the engine built from the branch. Start two separate processes with the same deterministic scene, camera, resolution and no TAA. For each process set `lights_and_shadows/megalights/samples` in `override.cfg` within the project to the intended value, under `[rendering]`.

```sh
mkdir -p /tmp/exact /tmp/sampled
# In the engine's executable respond to the configured Forward+ Vulkan display.
CZ_ML_OUT=/tmp/exact CZ_ML_LIGHTS=64 CZ_ML_BUDGET=0 CZ_ML_FRAMES=2 \
  godot --path . --rendering-method forward_plus --script res://smoke.gd
# Change the override value to 4 before the next invocation.
CZ_ML_OUT=/tmp/sampled CZ_ML_LIGHTS=64 CZ_ML_BUDGET=4 CZ_ML_FRAMES=64 \
  godot --path . --rendering-method forward_plus --script res://smoke.gd
python3 check_frames.py /tmp/exact /tmp/sampled --preview comparison.png
```

Repeat with one light and compare using `--single` to exercise the exact fallback. A 256-light run is a stress smoke, not a performance benchmark. The frame comparison needs NumPy and Pillow; it checks stochastic variation, mean direct-light energy in a fixed image region and convergence against exact rendering with linear tonemapping. The optional comparison strip shows exact, one noisy frame and an **offline** 64-frame mean, not an in-engine denoiser.

A real GPU performance comparison should hold visible lighting, shadow atlas settings, scene, resolution, camera path and shader warmup constant. Measure shadow-map production and opaque shading separately, and cover occluder/camera motion with temporal reconstruction disabled and enabled. A CPU Vulkan renderer can validate rendering and fallback behavior but cannot establish production GPU savings.
