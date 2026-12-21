/*!
\brief Post processing pass implementing Neural Super Resolution through a compute pass
\file PVRSuperResolution/NeuralSuperResolution.h
\author PowerVR by Imagination, Developer Technology Team
\copyright Copyright (c) Imagination Technologies Limited.
*/
#pragma once

#include <condition_variable>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <atomic>
#include <vector>

#include "glm/glm.hpp"
#include "VulkanComputePostProcessingPass.h"

namespace pvr {

/// <summary>SuperResolution base postprocessing pass.</summary>
class NeuralSuperResolution : public VulkanComputePostProcessingPass
{
public:
	/// <summary>Constructor.</summary>
	/// <param name="postprocessingPassOrder">Enum to know what order each specific post processing pass ocuppies (first, intermediate, last).</param>
	/// <param name="postProcessingMethod">Technique implemented by this instance across all available.</param>
	NeuralSuperResolution(PostprocessingPassOrder postprocessingPassOrder, PostProcessingMethod postProcessingMethod)
		: VulkanComputePostProcessingPass(postprocessingPassOrder, PostProcessingMethod::NeuralSuperResolution)
	{
		logMessage("\nNOTE: Neural Super Resolution requires in the client application the DynamicMap pointer to declare a jitter variable and update it every frame with the "
				   "jitter value used to draw the scene");
		logMessage("    Declare the variables like:");
		logMessage("        dynamicMap->setValue(\" jitterX\", 0.001234f);");
		logMessage("        dynamicMap->setValue(\" jitterY\", 0.005678f);");
		logMessage("    The values will be retrieved in the PVRSuperResolution library with:");
		logMessage("        float jitterX = _dynamicMap.getValue(\" jitterX\", -999.0f);");
		logMessage("        float jitterY = _dynamicMap.getValue(\" jitterY\", -999.0f);\n");
	}

	/// <summary>Build a descriptor pool to allocate descriptor sets from.</summary>
	void buildDescriptorPool() override;

	/// <summary>Build the descriptor layouts for the portable NSR and input preprocessing pipelines.</summary>
	void buildDescriptorSetLayouts() override;

	/// <summary>Allocate descriptor sets for both portable NSR pipelines.</summary>
	void allocateDescriptorSets() override;

	/// <summary>Update descriptor sets for both portable NSR pipelines.</summary>
	void updateDescriptorSets() override;

	/// <summary>Build the pipeline layouts for both portable NSR pipelines.</summary>
	void buildPipelineLayouts() override;

	/// <summary>Command buffer to record to the SuperResolution commands for later submission.</summary>
	/// <param name="commandBuffer">Command buffer to record to.</param>
	/// <param name="commandBufferIndex">When the SuperResolution algorithm is initialized, a value is provided in 
	/// VulkanComputeInitializationData::numberCommandBuffer with the amount of command buffers that will be recorded for 
	/// the algorithm (to cover all the swapchain images / internal amount of frames an engine could have). This parameter indicates
	/// what command buffer index in the range [0, VulkanComputeInitializationData::numberCommandBuffer - 1] to record to.</param>
	void recordCommands(VkCommandBuffer commandBuffer, uint32_t commandBufferIndex);

	/// <summary>Method called from the client to allow the library to run any per-frame updates like updating
	/// Uniform Buffer Object contents before submitting recorded commands from a specific swapchain index.</summary>
	/// <param name="swapchainIndex">Index of the swapchain used byt he current frame update.</param>
	/// <remarks>Only the per-frame resources of <paramref name="swapchainIndex"/> are written (jitter buffer, sr_prev
	/// binding of that index's descriptor set).</remarks>
	void frameUpdate(int swapchainIndex);

	/// <summary>Request a dump of upcoming shader inputs and outputs.</summary>
	void requestInputDump(uint32_t frameCount, const std::string& rootDirectory) override;

	/// <summary>Collect completed input dumps.</summary>
	void harvestInputDumps() override;

	/// <summary>Release resources owned by the pass.</summary>
	~NeuralSuperResolution() override;

	/// <summary>Setter for _jitter.</summary>
	void setJitter(glm::vec2 jitter) { _jitter = jitter; }

protected:
	/// <summary>Method to build a sampler used by each SuperResolution pass instance.</summary>
	void buildSampler();

	/// <summary>Method to build any buffers required.</summary>
	void buildBuffers() override;

	/// <summary>Method to build pipelines used by each SuperResolution pass instance.</summary>
	void buildPipelines() override;

	/// <summary>Descriptor sets used by the color/depth and motion preprocessing pipeline.</summary>
	std::vector<VkDescriptorSet> _vectorPreprocessDescriptorSet;

	/// <summary>Descriptor sets used to copy the packed output buffer into the output image.</summary>
	std::vector<VkDescriptorSet> _vectorOutputDescriptorSet;

	/// <summary>Per-frame packed input images used by the portable shader.</summary>
	std::vector<VkImage> _vectorPackedInputImage;
	std::vector<VkDeviceMemory> _vectorPackedInputImageDeviceMemory;
	std::vector<VkImageView> _vectorPackedInputImageView;

	/// <summary>Per-frame buffers used for jitter, motion vectors, and output pixels.</summary>
	std::vector<VkBuffer> _vectorJitterBuffer;
	std::vector<VkBuffer> _vectorMotionBuffer;
	std::vector<VkBuffer> _vectorOutputBuffer;
	std::vector<VkDeviceMemory> _vectorJitterBufferDeviceMemory;

	/// <summary>Pixel jitter applied by the application using this library, needs to be updated each frame.</summary>
	glm::vec2 _jitter;

	/// <summary>Amount of rotating staging slots used by the shader-input/output dump (mirrors the UE5 reference).</summary>
	static constexpr uint32_t DumpSlotCount = 4;

	/// <summary>One rotating staging slot for the shader-input/output dump (host-visible readback buffers for the
	/// packed input image / motion buffer / sr_prev image / output buffer plus a completion event).</summary>
	struct DumpSlot
	{
		/// <summary>Staging buffer for the packed input image (960x540 RGBA8).</summary>
		VkBuffer xBuffer{ VK_NULL_HANDLE };
		/// <summary>Staging buffer for the motion buffer (f32 [2][540][960]).</summary>
		VkBuffer mBuffer{ VK_NULL_HANDLE };
		/// <summary>Staging buffer for the image bound as sr_prev (1920x1080 RGBA8).</summary>
		VkBuffer prevBuffer{ VK_NULL_HANDLE };
		/// <summary>Staging buffer for the output buffer (1920x1080 RGBA8).</summary>
		VkBuffer outBuffer{ VK_NULL_HANDLE };
		/// <summary>Device memory of the staging buffers.</summary>
		VkDeviceMemory xMemory{ VK_NULL_HANDLE }, mMemory{ VK_NULL_HANDLE }, prevMemory{ VK_NULL_HANDLE }, outMemory{ VK_NULL_HANDLE };
		/// <summary>Host-visible mappings of the staging buffers.</summary>
		void* xPtr{ nullptr };
		void* mPtr{ nullptr };
		void* prevPtr{ nullptr };
		void* outPtr{ nullptr };
		/// <summary>Completion event, set by the GPU after the staging copies.</summary>
		VkEvent event{ VK_NULL_HANDLE };
		/// <summary>Whether the GPU copies for this slot are still in flight.</summary>
		bool inFlight{ false };
		/// <summary>Directory the dumped frame is written to.</summary>
		std::string frameDir;
		/// <summary>Jitter values exactly as written to the jitter buffer (vertical first).</summary>
		float jitterVertical{ 0.0f };
		float jitterHorizontal{ 0.0f };
		/// <summary>meta.json contents for the dumped frame.</summary>
		std::string metaJson;
	};

	/// <summary>One dumped frame copied out of the GPU staging buffers, written to disk on the worker thread.</summary>
	struct DumpedFrame
	{
		/// <summary>Directory the dumped frame is written to.</summary>
		std::string frameDir;
		/// <summary>Jitter values exactly as written to the jitter buffer (vertical first).</summary>
		float jitterVertical{ 0.0f };
		float jitterHorizontal{ 0.0f };
		/// <summary>meta.json contents for the dumped frame.</summary>
		std::string metaJson;
		/// <summary>Packed input image (960x540 RGBA8).</summary>
		std::vector<unsigned char> x;
		/// <summary>Motion buffer (f32 [2][540][960]).</summary>
		std::vector<unsigned char> m;
		/// <summary>Image bound as sr_prev (1920x1080 RGBA8).</summary>
		std::vector<unsigned char> prev;
		/// <summary>Output buffer (1920x1080 RGBA8).</summary>
		std::vector<unsigned char> out;
	};

	/// <summary>Build the dump staging buffers/events (lazily, on the first dumped frame).</summary>
	void buildDumpResources();

	/// <summary>Destroy the dump staging buffers/events.</summary>
	void destroyDumpResources();

	/// <summary>Build the dump staging resources if they have not been built yet.
	/// <returns>True if the staging resources are ready (or were already created).</returns></summary>
	bool buildDumpResourcesIfNeeded();

	/// <summary>Record the GPU copies of this frame's shader inputs/outputs into a free staging slot and set its
	/// completion event (mirrors the UE5 reference). Called from recordCommands when a dump session is active.</summary>
	/// <param name="commandBuffer">Command buffer to record the copies into.</param>
	/// <param name="commandBufferIndex">Swapchain index of the frame being recorded.</param>
	void recordDumpCopies(VkCommandBuffer commandBuffer, uint32_t commandBufferIndex);

	/// <summary>Start the dump file-writing worker thread (no-op if already running).</summary>
	void startDumpWorker();

	/// <summary>Stop and join the dump file-writing worker thread (no-op if not running).</summary>
	void stopDumpWorker();

	/// <summary>Write one dumped frame to disk (rgb/depth/motion/sr_prev/sdk_output TGAs + motion.bin + jitter.txt
	/// + meta.json).</summary>
	/// <param name="frame">The dumped frame data (already copied out of the GPU staging buffers).</param>
	/// <returns>True if all the files were written successfully.</returns>
	bool writeDumpFrame(const DumpedFrame& frame);

	/// <summary>Build the meta.json contents for a dumped frame.</summary>
	/// <param name="frameNumber">Consecutive number of the dumped frame (1-based).</param>
	/// <param name="jitterVertical">Jitter vertical value written to the jitter buffer.</param>
	/// <param name="jitterHorizontal">Jitter horizontal value written to the jitter buffer.</param>
	/// <param name="historyDescription">Description of the image bound as sr_prev (for the meta.json "sr_prev" field).</param>
	std::string buildMetaJson(uint32_t frameNumber, float jitterVertical, float jitterHorizontal,
		const std::string& historyDescription) const;

	/// <summary>Number of frames to dump once the delay has elapsed (0 = no dump requested).</summary>
	uint32_t _dumpPendingFrames{ 0 };

	/// <summary>Root directory for the dump session.</summary>
	std::string _dumpRootDir{ "NSRDump" };

	/// <summary>Directory of the active dump session (<root>/timestamp).</summary>
	std::string _dumpSessionDir;

	/// <summary>Total number of frames to dump in the active session (0 = no active session).</summary>
	uint32_t _dumpSessionTotal{ 0 };

	/// <summary>Number of frames of the active session already queued for staging.</summary>
	uint32_t _dumpSessionQueued{ 0 };

	/// <summary>Number of requested frames dropped (all staging slots busy).</summary>
	uint32_t _dumpSessionDropped{ 0 };

	/// <summary>Number of frames written to disk so far in the active session.</summary>
	std::atomic<uint32_t> _dumpSessionWritten{ 0 };

	/// <summary>Whether the end-of-session summary log message has been printed.</summary>
	bool _dumpSessionSummaryLogged{ false };

	/// <summary>Total number of NSR frames recorded since init (used for the dump delay).</summary>
	uint32_t _dumpFramesSeen{ 0 };

	/// <summary>Frames to skip before starting a requested dump session (mirrors the UE5 reference).</summary>
	uint32_t _dumpDelayFrames{ 120 };

	/// <summary>Whether the dump staging resources have been created.</summary>
	bool _dumpResourcesCreated{ false };

	/// <summary>Whether creating the dump staging resources failed (dump disabled for good).</summary>
	bool _dumpResourcesFailed{ false };

	/// <summary>Rotating dump staging slots.</summary>
	DumpSlot _dumpSlot[DumpSlotCount];

	/// <summary>File-writing worker thread (started lazily on requestInputDump, stopped in the destructor).</summary>
	std::thread _dumpWorker;

	/// <summary>Queue of dumped frames waiting to be written to disk.</summary>
	std::queue<DumpedFrame> _dumpWriteQueue;

	/// <summary>Mutex guarding _dumpWriteQueue / _dumpWorkerStop.</summary>
	std::mutex _dumpWriteMutex;

	/// <summary>Condition variable signalling new dump frames / stop to the worker thread.</summary>
	std::condition_variable _dumpWriteCondition;

	/// <summary>Flag to stop the dump file-writing worker thread.</summary>
	bool _dumpWorkerStop{ false };

	/// <summary>Persistent host-visible mappings of the per-swapchain-index jitter buffers (so the dump can read
	/// exactly the values written to the shader, without re-mapping).</summary>
	std::vector<void*> _vectorJitterBufferMapped;

	/// <summary>Size of the previous frame history ring.</summary>
	static constexpr uint32_t HistoryRingSize = 8;

	/// <summary>History ring: the previous NSR output is the next frame's history
	/// Frame N reads slot (N-1)%8 (the neutral black image on a camera cut) and
	/// recordCommands() copies the NSR output buffer into slot N%8.</summary>
	std::vector<VkImage>        _historyImage;
	std::vector<VkDeviceMemory> _historyImageDeviceMemory;
	std::vector<VkImageView>    _historyImageView;

	/// <summary>Neutral (black) history image, bound as sr_prev on a camera cut.</summary>
	VkImage        _historyNeutralImage{ VK_NULL_HANDLE };
	VkDeviceMemory _historyNeutralImageDeviceMemory{ VK_NULL_HANDLE };
	VkImageView    _historyNeutralImageView{ VK_NULL_HANDLE };

	/// <summary>History ring creation flag</summary>
	bool _historyInitialized{ false };

	/// <summary>Number of frameUpdate() calls since init, wrapped modulo HistoryRingSize (frame N writes slot
	/// N%8, which the next frame reads).</summary>
	uint32_t _historyFrameCount{ 0 };

	/// <summary>The history ring image (or the neutral image) bound as sr_prev for the current frame, used by
	/// the input-frame dump. Valid only when _historyInitialized.</summary>
	VkImage _historyCurrentReadImage{ VK_NULL_HANDLE };

	/// <summary>Create the history ring + neutral images, memory and views. The one-time black fill is recorded
	/// into the init command buffer by buildBuffers() (mirrors the UE5 reference, which defers the fill to the
	/// first command buffer).</summary>
	void buildHistoryResources();

	/// <summary>Destroy the history ring + neutral images (waits for the device first so no per-frame history
	/// copy is in flight).</summary>
	void destroyHistoryResources();
};

} // namespace pvr
