## SDK v5.18 (Release 26.3)

### General

* Added the Vulkan NeuralSuperResolution demo
* Added uniform-grid spatial acceleration to the Vulkan SPHFluidSimulation demo, replacing the O(N^2) neighbour search, and fixed a velocity data race in the force pass
* Split the Vulkan Subgroups demo into separate compute and graphics queues
* Fixed the Vulkan swapchain image count so that at least the surface minimum number of images is requested, and fixed on-screen render pass synchronization (write-after-write hazard)
* Fixed a heap corruption in the Vulkan Supernova demo caused by PVRSuperResolution passes destroying their Vulkan objects twice, and fixed a render pass leak
* Fixed descriptor pool sizing (VK_ERROR_OUT_OF_POOL_MEMORY) in the Vulkan GnomeHorde, ImageBasedLighting, TimelineSemaphores and Shadows demos
* Fixed frame synchronization in the Vulkan IntroducingPVRVk demo
* Fixed debug utils label usage in the Vulkan HybridSoftShadows demo
* Fixed PVRShell teardown when view initialization fails, and a Wayland teardown crash on headless compositors
* Fixed resource release in the OpenGL ES IMGTextureFilterCubic, IMGFramebufferDownsample and PostProcessing demos, and in the OpenGL ES and Vulkan HelloAPI Wayland demos


## SDK v5.17 (Release 26.2)

### General

* Added two new Vulkan Demos: NeuralSuperResolution and LUT_ColorCorrection
* Added new command line argument to capture the stderr and stdout messages (-log)
* Fixed Vulkan Multithreading Demo Crash
* Fixed Vulkan PostProcessing Demo Crash
* Fixed Vulkan TimelineSemaphore Android Demo Crash
* Fixed Vulkan SPHFluidSimulation Android Demo Sync Issue
* Fixed Vulkan AmbientOcclusion Demo Flickering
* Fixed Vulkan IntroductionPVRVK Demo Crash
* Fixed Vulkan Bumpmap Demo Crash


### Examples

* Added new OpenGL ES example: LUTColorCorrection.
* Added new Vulkan example: Supernova.


## SDK v5.16 (Release 26.1)

### General

* CMake and Gradle refactor: Gradle modernization, improved robustness of CMake project structure and build times, optimized Gradle & CMake interaction.
* Added new framework library: PVRSuperResolution including sharpening and spatial upscaling techniques.
* Improved NNEnvironment baked environment texture.
* Improved OpenCL clGetDeviceIDs returning CL_DEVICE_NOT_FOUND error handling.

### Examples

* Added new OpenGL ES example: LUTColorCorrection.
* Added new Vulkan example: Supernova.


## SDK v5.15 (Release 25.2)

### General

* Fixed OpenGLES HelloWorld and Vulkan HelloWorld Android compile error.
* Improved Vulkan AntiAliasing MSAA: Using subpassLoad for resolve instead of texelFetch (on-chip memory).
* Improved all Vulkan samples: Avoid segfaults if swapchain creation fails (ensuring all per-frame fences are waited on during cleanup).
)
* Android builds update: 16KB page size apks built as default (using Gradle 8.13.1, JDK 21, CMake 3.22.1 and NDK 29.0.14206865).
* Updated Android Vulkan validation layers.
* Avoid enabling GPU-asset-validation when it will be unsupported (only supported on Vulkan 1.1 and above).

### Examples

* Added new Vulkan example: NeuralNetworkEnvironment.


## SDK v5.14 (Release 25.1)

### General

* Fixed Vulkan HelloAPI for Wayland, had missing calls to wl_display_roundtrip and wl_surface_commit.
* Fixed Vulkan AmbientOcclusion segfault.
* Fixed Vulkan Bumpmap, wrongly placed beginQueueDebugLabel.
* Fixed Vulkan TimelineSemaphores, segfault on Linux Arm64 and validation warning.
* Fixed Open GLES ImageBasedLighting ASTC support test.
* Updated PVRVFrame libraries (@8d3918c4d7).
* Updated Validation error policy, not anymore early application exit.

### Examples

* Added new Vulkan example: YCbCrTextureSampling.
* Added new OpenCL example: PrefixSum.


## SDK v5.13 (Release 24.2)

### General

* Updated PVRScopeDeveloper libraries (@04bfc7e).
* Updated PVRVFrame libraries (@cbf695b).
* Updated Vulkan Android validation layers to v1.2.189.2 Taken from https://github.com/KhronosGroup/Vulkan-ValidationLayers/releases/tag/sdk-1.2.189.2
* Added extra Vulkan debug marker API calls to all Vulkan samples.
* Android builds gradle version update 3.5.3 -> 4.0.1 & NDK version update 20.0.5594570 -> 26.2.11394342
* Fixed: VulkanAntiAliasing wrong API utilization.
* Fixed wrong render pass extents in PVRShell being set for events setting width & height to (0, 0).
* Fixed: VulkanHelloRayTracing incorrect VkAccelerationStructureGeometryTrianglesDataKHR::maxVertex value.
* Fixed: VulkanHelloRayTracing incorrect image layout transitions for offscreen image used to render to.
* Fixed: VulkanHelloRayTracing had redundant call to set the acceleration structure buffer already provided.
* Fixed: Framework incorrect VkAccelerationStructureGeometryTrianglesDataKHR::maxVertex value.
* Fixed: removed unused extension VK_KHR_ray_query from VulkanHybridRefractions.

### Examples

* Added new GLES automotive example: Surround View.


## SDK (Release 24.1)

### General

* Changes in CMake to speed up Android builds. Downgraded CMake to v3.10 and Gradle to v3.5.3. NDK 20.0.5594570 is a valid version when cross compiling for Android from Windows / Linux.
* Fixed PVRVk getCacheMaxDataSize(), initializing dataSize parameter handed to vkGetPipelineCacheData to identify cases where pipeline cached data has size 0.
* Fixed over 170 compilation warnings.

### Examples

* Added new Vulkan example: Antialiasing (MSAA, FXAA, TAA).
* Fixed VulkanTimelineSemaphores example crashing on early exit when the extension is not supported.
* Fixed VulkanSubgroups example no ouput on BXM-8-256: Workgroup width was being set to zero during setup.
* Fixed OpenGLESPostProcessing and VulkanPostProcessing small artifacts on the edge of the mesh when no post processing method is being applied.
* Fixed making several SDK demos time deterministic when using the -forceframetime parameter (OpenGLESDeferredShading, OpenGLESGameOfLife, OpenGLESParticleSystem, VulkanDeferredShading, VulkanDeferredShadingPFX, VulkanGameOfLife, VulkanGnomeHorde, ParticleSystemGPU).
* Fixed VulkanHelloRayTracing various buffers being built with not optimal memory properties.

## 