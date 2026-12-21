/*!
\brief Post processing pass implementing Neural Super Resolution through a compute pass
\file PVRSuperResolution/NeuralSuperResolution.cpp
\author PowerVR by Imagination, Developer Technology Team
\copyright Copyright (c) Imagination Technologies Limited.
*/

#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>
#include <thread>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <algorithm>
#include <ctime>

#if defined(_WIN32)
#include <direct.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#endif

#include "NeuralSuperResolution.h"
#include "Log.h"
#include "FileIO.h"
#include "DynamicMap.h"
#include "PVRCore/textureio/TGAWriter.h"
#include "PVRCore/stream/FileStream.h"

namespace
{

const uint32_t ShaderWidth = 960;
const uint32_t ShaderHeight = 540;
const uint32_t ShaderOutputWidth = ShaderWidth * 2;
const uint32_t ShaderOutputHeight = ShaderHeight * 2;

//! Staging buffer sizes (mirrors UE5 dump)
const uint64_t DumpXBytes  = 960ull  * 540ull  * 4ull;
const uint64_t DumpMBytes  = 2ull    * 540ull  * 960ull * 4ull;
const uint64_t DumpHRBytes = 1920ull * 1080ull * 4ull;

const char* PortableShaderName = "NeuralSuperResolutionShader_Portable.csh.spv";
const char* PreprocessShaderName = "NeuralSuperResolutionShader_Preprocess.csh.spv";
const char* OutputShaderName = "NeuralSuperResolutionShader_Output.csh.spv";
const char* WeightsName = "NeuralSuperResolutionWeights_Portable.bin";

std::string assetPath(const char* fileName)
{
#if defined(__linux__) && !defined(__ANDROID__)
	return std::string("Assets_VulkanNeuralSuperResolution/") + fileName;
#else
	return fileName;
#endif
}

//! "YYYYMMDD_HHMMSS" timestamp for the dump session directory
std::string getTimestampString()
{
	time_t t = time(nullptr);
	struct tm tmValue;
#if defined(_WIN32)
	localtime_s(&tmValue, &t);
#else
	localtime_r(&t, &tmValue);
#endif
	char buffer[32] = {};
	std::snprintf(buffer, sizeof(buffer), "%04d%02d%02d_%02d%02d%02d",
		tmValue.tm_year + 1900, tmValue.tm_mon + 1, tmValue.tm_mday,
		tmValue.tm_hour, tmValue.tm_min, tmValue.tm_sec);
	return buffer;
}

//! Create all the directories in the path
void createDirectoriesRecursive(const std::string& path)
{
	if (path.empty()) { return; }
	std::string accumulated;
	for (size_t i = 0; i < path.size(); ++i)
	{
		accumulated += path[i];
		if ((i + 1 == path.size()) || (path[i + 1] == '/'))
		{
#if defined(_WIN32)
			::mkdir(accumulated.c_str());
#else
			::mkdir(accumulated.c_str(), 0755);
#endif
		}
	}
}

//! Write a TGA file
bool writeTgaFile(const std::string& path, uint32_t width, uint32_t height, const std::vector<unsigned char>& data, uint32_t stride)
{
	try
	{
		pvr::FileStream fileStream(path, "wb", false);
		pvr::writeTGA(fileStream, width, height, data.data(), stride);
		return true;
	}
	catch (const std::exception&)
	{
		return false;
	}
}

//! Write a raw binary/text file
bool writeRawFile(const std::string& path, const void* data, size_t size)
{
	try
	{
		pvr::FileStream fileStream(path, "wb", false);
		if (!fileStream.isWritable()) { return false; }
		fileStream.writeExact(1, size, data);
		return true;
	}
	catch (const std::exception&)
	{
		return false;
	}
}

}

namespace pvr
{

NeuralSuperResolution::~NeuralSuperResolution()
{
	stopDumpWorker();
	destroyDumpResources();

	for (size_t i = 0; i < _vectorJitterBufferMapped.size(); ++i)
	{
		if (_vectorJitterBufferMapped[i] != nullptr)
		{
			_vk->vkUnmapMemory(_device, _vectorJitterBufferDeviceMemory[i]);
			_vectorJitterBufferMapped[i] = nullptr;
		}
	}

	for (size_t i = 0; i < _vectorPackedInputImageView.size(); ++i)
	{
		if (_vectorPackedInputImageView[i] != VK_NULL_HANDLE) { _vk->vkDestroyImageView(_device, _vectorPackedInputImageView[i], nullptr); }
		if (_vectorPackedInputImage[i] != VK_NULL_HANDLE) { _vk->vkDestroyImage(_device, _vectorPackedInputImage[i], nullptr); }
		if (_vectorPackedInputImageDeviceMemory[i] != VK_NULL_HANDLE) { _vk->vkFreeMemory(_device, _vectorPackedInputImageDeviceMemory[i], nullptr); }
	}

	destroyHistoryResources();
}

void NeuralSuperResolution::buildDescriptorPool()
{
	std::vector<VkDescriptorType> descriptorTypes = {
		VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
	};
	std::vector<int> descriptorCounts = {
		static_cast<int>(_numberCommandBuffer * 8),
		static_cast<int>(_numberCommandBuffer * 5),
		static_cast<int>(_numberCommandBuffer * 2)
	};
	_descriptorPool = _vulkanResourceAllocator.buildDescriptorPool(descriptorTypes, descriptorCounts);
}

void NeuralSuperResolution::recordCommands(VkCommandBuffer commandBuffer, uint32_t commandBufferIndex)
{
	//! Shader-input dump
	_dumpFramesSeen += 1;
	if (_dumpPendingFrames > 0 && _dumpFramesSeen >= _dumpDelayFrames && _dumpSessionTotal == 0)
	{
		_dumpSessionDir = _dumpRootDir + "/" + getTimestampString();
		_dumpSessionTotal = _dumpPendingFrames;
		_dumpPendingFrames = 0;
		_dumpSessionDropped = 0;
		_dumpSessionWritten.store(0);
		_dumpSessionSummaryLogged = false;
		std::string message = "INFO: NSR dump: capturing " + std::to_string(_dumpSessionTotal) + " consecutive frames to " + _dumpSessionDir;
		logMessage(message.c_str());
	}

	VkBufferMemoryBarrier outputBufferBeforeWrite = {};
	outputBufferBeforeWrite.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
	outputBufferBeforeWrite.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
	outputBufferBeforeWrite.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	outputBufferBeforeWrite.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	outputBufferBeforeWrite.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	outputBufferBeforeWrite.buffer = _vectorOutputBuffer[commandBufferIndex];
	outputBufferBeforeWrite.offset = 0;
	outputBufferBeforeWrite.size = VK_WHOLE_SIZE;
	_vk->vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
		0, nullptr, 1, &outputBufferBeforeWrite, 0, nullptr);

	VkImageMemoryBarrier packedInputBeforeWrite = {};
	packedInputBeforeWrite.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	packedInputBeforeWrite.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
	packedInputBeforeWrite.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	packedInputBeforeWrite.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
	packedInputBeforeWrite.newLayout = VK_IMAGE_LAYOUT_GENERAL;
	packedInputBeforeWrite.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	packedInputBeforeWrite.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	packedInputBeforeWrite.image = _vectorPackedInputImage[commandBufferIndex];
	packedInputBeforeWrite.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

	VkBufferMemoryBarrier motionBeforeWrite = {};
	motionBeforeWrite.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
	motionBeforeWrite.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
	motionBeforeWrite.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	motionBeforeWrite.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	motionBeforeWrite.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	motionBeforeWrite.buffer = _vectorMotionBuffer[commandBufferIndex];
	motionBeforeWrite.offset = 0;
	motionBeforeWrite.size = VK_WHOLE_SIZE;
	_vk->vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
		0, nullptr, 1, &motionBeforeWrite, 1, &packedInputBeforeWrite);

	_vk->vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, _vectorPipeline[1]);
	_vk->vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, _vectorPipelineLayout[1], 0, 1,
		&_vectorPreprocessDescriptorSet[commandBufferIndex], 0, nullptr);
	_vk->vkCmdDispatch(commandBuffer, (ShaderWidth + 7) / 8, (ShaderHeight + 7) / 8, 1);

	VkImageMemoryBarrier packedInputForRead = {};
	packedInputForRead.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	packedInputForRead.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	packedInputForRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	packedInputForRead.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
	packedInputForRead.newLayout = VK_IMAGE_LAYOUT_GENERAL;
	packedInputForRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	packedInputForRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	packedInputForRead.image = _vectorPackedInputImage[commandBufferIndex];
	packedInputForRead.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

	VkBufferMemoryBarrier motionForRead = {};
	motionForRead.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
	motionForRead.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	motionForRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	motionForRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	motionForRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	motionForRead.buffer = _vectorMotionBuffer[commandBufferIndex];
	motionForRead.offset = 0;
	motionForRead.size = VK_WHOLE_SIZE;
	_vk->vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
		0, nullptr, 1, &motionForRead, 1, &packedInputForRead);

	_vk->vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, _vectorPipeline[0]);
	_vk->vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, _vectorPipelineLayout[0], 0, 1,
		&_vectorDescriptorSet[commandBufferIndex], 0, nullptr);
	_vk->vkCmdDispatch(commandBuffer, ShaderWidth / 16, ShaderHeight, 1);

	VkBufferMemoryBarrier outputBufferForRead = {};
	outputBufferForRead.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
	outputBufferForRead.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	outputBufferForRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	outputBufferForRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	outputBufferForRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	outputBufferForRead.buffer = _vectorOutputBuffer[commandBufferIndex];
	outputBufferForRead.offset = 0;
	outputBufferForRead.size = VK_WHOLE_SIZE;
	_vk->vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
		0, nullptr, 1, &outputBufferForRead, 0, nullptr);

	_vk->vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, _vectorPipeline[2]);
	_vk->vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, _vectorPipelineLayout[2], 0, 1,
		&_vectorOutputDescriptorSet[commandBufferIndex], 0, nullptr);
	_vk->vkCmdDispatch(commandBuffer, (ShaderOutputWidth + 7) / 8, (ShaderOutputHeight + 7) / 8, 1);

	//! Shader-input dump: copy out this frame's inputs/outputs 
	if (_dumpSessionTotal > 0 && _dumpSessionQueued < _dumpSessionTotal)
	{
		recordDumpCopies(commandBuffer, commandBufferIndex);
	}

	//! History ring: copy this frame's NSR output buffer into the slot the next frame will read.
	//! The slot is left in SHADER_READ_ONLY_OPTIMAL so per-frame reads need no extra barrier.
	if (_historyInitialized)
	{
		const uint32_t writeSlot = (_historyFrameCount + HistoryRingSize - 1) % HistoryRingSize;

		VkBufferMemoryBarrier outputBufferForHistoryCopy = {};
		outputBufferForHistoryCopy.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
		outputBufferForHistoryCopy.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
		outputBufferForHistoryCopy.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		outputBufferForHistoryCopy.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		outputBufferForHistoryCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		outputBufferForHistoryCopy.buffer = _vectorOutputBuffer[commandBufferIndex];
		outputBufferForHistoryCopy.offset = 0;
		outputBufferForHistoryCopy.size = VK_WHOLE_SIZE;

		VkImageMemoryBarrier historySlotForWrite = {};
		historySlotForWrite.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		historySlotForWrite.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
		historySlotForWrite.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		historySlotForWrite.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		historySlotForWrite.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		historySlotForWrite.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		historySlotForWrite.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		historySlotForWrite.image = _historyImage[writeSlot];
		historySlotForWrite.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

		_vk->vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
			0, nullptr, 1, &outputBufferForHistoryCopy, 1, &historySlotForWrite);

		VkBufferImageCopy historyCopy = {};
		historyCopy.bufferRowLength = ShaderOutputWidth;
		historyCopy.bufferImageHeight = ShaderOutputHeight;
		historyCopy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		historyCopy.imageExtent = { ShaderOutputWidth, ShaderOutputHeight, 1 };
		_vk->vkCmdCopyBufferToImage(commandBuffer, _vectorOutputBuffer[commandBufferIndex], _historyImage[writeSlot],
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &historyCopy);

		VkImageMemoryBarrier historySlotForRead = {};
		historySlotForRead.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		historySlotForRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		historySlotForRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		historySlotForRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		historySlotForRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		historySlotForRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		historySlotForRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		historySlotForRead.image = _historyImage[writeSlot];
		historySlotForRead.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		_vk->vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
			0, nullptr, 0, nullptr, 1, &historySlotForRead);
	}
}

void NeuralSuperResolution::frameUpdate(int swapchainIndex)
{
	//! The application passes the scene's pixel jitter J (the value used to shift the scene draw,
	//! +Jx px right, +Jy px down, mirroring the engine's TemporalJitterPixels). The shader buffer receives the negation of both axes
	std::vector<float> jitter = {
		-_dynamicMap->getValue("jitterY", 0.0f),
		-_dynamicMap->getValue("jitterX", 0.0f)
	};

	//! The per-swapchain-index jitter buffers are kept persistently mapped (so the input-frame dump can read
	//! exactly the values written to the shader without re-mapping). Write straight into the mapping when it
	//! is available, otherwise fall back to the map/write/unmap path
	if ((_vectorJitterBufferMapped.size() > swapchainIndex) && (_vectorJitterBufferMapped[swapchainIndex] != nullptr))
	{
		std::memcpy(_vectorJitterBufferMapped[swapchainIndex], jitter.data(), sizeof(float) * jitter.size());
	}
	else
	{
		_vulkanResourceAllocator.copyInformationToHostVisibleMemory(
			_vectorJitterBufferDeviceMemory[swapchainIndex], jitter.data(), sizeof(float) * jitter.size());
	}

	//! History ring: Bind this frame's sr_prev - the neutral black image on a camera cut, an application-selected
	//! slot ("historySlot" key), or the slot written by the previous frame (closed loop: the previous NSR output
	//! is this frame's history). The NSR output buffer of this frame is copied into slot _historyFrameCount%8 by
	//! recordCommands().
	if (_historyInitialized)
	{
		const bool cameraCut = _dynamicMap->getValue<bool>("cameraCut", false);
		const int historySlotOverride = _dynamicMap->getValue<int>("historySlot", -1);

		VkImageView historyView;
		VkImage historyImage;
		if (cameraCut)
		{
			historyView = _historyNeutralImageView;
			historyImage = _historyNeutralImage;
		}
		else if ((historySlotOverride >= 0) && (historySlotOverride < static_cast<int>(HistoryRingSize)))
		{
			historyView = _historyImageView[historySlotOverride];
			historyImage = _historyImage[historySlotOverride];
		}
		else
		{
			const uint32_t readSlot = (_historyFrameCount + HistoryRingSize - 1) % HistoryRingSize;
			historyView = _historyImageView[readSlot];
			historyImage = _historyImage[readSlot];
		}

		//! The input-frame dump copies out exactly this image (the one bound as sr_prev)
		_historyCurrentReadImage = historyImage;

		const uint32_t setIndex = static_cast<uint32_t>(swapchainIndex);
		if (setIndex < _vectorDescriptorSet.size())
		{
			VkDescriptorImageInfo historyImageInfo = { _sampler, historyView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
			VkWriteDescriptorSet historyWrite = {};
			historyWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			historyWrite.dstSet = _vectorDescriptorSet[setIndex];
			historyWrite.dstBinding = 6;
			historyWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			historyWrite.descriptorCount = 1;
			historyWrite.pImageInfo = &historyImageInfo;
			_vk->vkUpdateDescriptorSets(_device, 1, &historyWrite, 0, nullptr);
		}

		_historyFrameCount = (_historyFrameCount + 1) % HistoryRingSize;
	}
}

void NeuralSuperResolution::requestInputDump(uint32_t frameCount, const std::string& rootDirectory)
{
	if (frameCount == 0) { return; }

	if (_dumpSessionTotal > 0)
	{
		std::string message = "WARNING: NSR dump: a capture is already running (" + std::to_string(_dumpSessionQueued) + "/" +
			std::to_string(_dumpSessionTotal) + ") - request ignored.";
		logMessage(message.c_str());
		return;
	}

	_dumpPendingFrames = frameCount;
	_dumpRootDir = rootDirectory.empty() ? std::string("NSRDump") : rootDirectory;
	startDumpWorker();

	std::string message = "INFO: NSR dump: will capture the next " + std::to_string(frameCount) +
		" consecutive frames (after a delay of " + std::to_string(_dumpDelayFrames) + " frames) to " + _dumpRootDir;
	logMessage(message.c_str());
}

void NeuralSuperResolution::harvestInputDumps()
{
	if (!_dumpResourcesCreated) { return; }

	for (DumpSlot& slot : _dumpSlot)
	{
		if (!slot.inFlight) { continue; }
		if (_vk->vkGetEventStatus(_device, slot.event) != VK_EVENT_SET) { continue; }

		DumpedFrame frame;
		frame.frameDir = slot.frameDir;
		frame.jitterVertical = slot.jitterVertical;
		frame.jitterHorizontal = slot.jitterHorizontal;
		frame.metaJson = slot.metaJson;
		frame.x.resize(DumpXBytes);
		frame.m.resize(DumpMBytes);
		frame.prev.resize(DumpHRBytes);
		frame.out.resize(DumpHRBytes);
		std::memcpy(frame.x.data(), slot.xPtr, DumpXBytes);
		std::memcpy(frame.m.data(), slot.mPtr, DumpMBytes);
		std::memcpy(frame.prev.data(), slot.prevPtr, DumpHRBytes);
		std::memcpy(frame.out.data(), slot.outPtr, DumpHRBytes);

		//! The GPU is done with this slot (the event was set after the copies)
		_vk->vkResetEvent(_device, slot.event);
		slot.inFlight = false;

		{
			std::lock_guard<std::mutex> lock(_dumpWriteMutex);
			_dumpWriteQueue.push(std::move(frame));
		}
		_dumpWriteCondition.notify_one();
	}

	//! End-of-session summary 
	if (_dumpSessionTotal > 0 && !_dumpSessionSummaryLogged &&
		(_dumpSessionWritten.load() + _dumpSessionDropped >= _dumpSessionTotal))
	{
		_dumpSessionSummaryLogged = true;
		std::string message = "INFO: NSR dump: session complete (" + std::to_string(_dumpSessionWritten.load()) + "/" +
			std::to_string(_dumpSessionTotal) + " frames written, " + std::to_string(_dumpSessionDropped) + " dropped) in " + _dumpSessionDir;
		logMessage(message.c_str());
	}
}

void NeuralSuperResolution::buildDumpResources()
{
	for (DumpSlot& slot : _dumpSlot)
	{
		const uint64_t sizes[4] = { DumpXBytes, DumpMBytes, DumpHRBytes, DumpHRBytes };
		VkBuffer* buffers[4] = { &slot.xBuffer, &slot.mBuffer, &slot.prevBuffer, &slot.outBuffer };
		VkDeviceMemory* memories[4] = { &slot.xMemory, &slot.mMemory, &slot.prevMemory, &slot.outMemory };
		void** pointers[4] = { &slot.xPtr, &slot.mPtr, &slot.prevPtr, &slot.outPtr };

		bool ok = true;
		for (int i = 0; i < 4; ++i)
		{
			_vulkanResourceAllocator.buildBuffer(sizes[i], VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &_queueFamilyIndex,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, nullptr, *buffers[i], *memories[i]);
			if (_vk->vkMapMemory(_device, *memories[i], 0, sizes[i], 0, pointers[i]) != VK_SUCCESS) { ok = false; }
		}

		VkEventCreateInfo eventCreateInfo = {};
		eventCreateInfo.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO;
		if (_vk->vkCreateEvent(_device, &eventCreateInfo, nullptr, &slot.event) != VK_SUCCESS) { ok = false; }

		if (!ok)
		{
			logMessage("ERROR: NSR dump: could not create the staging buffers/events - dump disabled.");
			_dumpResourcesFailed = true;
			destroyDumpResources();
			return;
		}
	}

	_dumpResourcesCreated = true;
}

void NeuralSuperResolution::destroyDumpResources()
{
	// Make sure no staging copy is in flight before freeing the buffers
	if (_dumpResourcesCreated)
	{
		_vk->vkDeviceWaitIdle(_device);
	}

	for (DumpSlot& slot : _dumpSlot)
	{
		if (slot.xPtr != nullptr) { _vk->vkUnmapMemory(_device, slot.xMemory); slot.xPtr = nullptr; }
		if (slot.mPtr != nullptr) { _vk->vkUnmapMemory(_device, slot.mMemory); slot.mPtr = nullptr; }
		if (slot.prevPtr != nullptr) { _vk->vkUnmapMemory(_device, slot.prevMemory); slot.prevPtr = nullptr; }
		if (slot.outPtr != nullptr) { _vk->vkUnmapMemory(_device, slot.outMemory); slot.outPtr = nullptr; }

		VkBuffer buffers[4] = { slot.xBuffer, slot.mBuffer, slot.prevBuffer, slot.outBuffer };
		VkDeviceMemory memories[4] = { slot.xMemory, slot.mMemory, slot.prevMemory, slot.outMemory };
		for (int i = 0; i < 4; ++i)
		{
			if (buffers[i] != VK_NULL_HANDLE) { _vk->vkDestroyBuffer(_device, buffers[i], nullptr); }
			if (memories[i] != VK_NULL_HANDLE) { _vk->vkFreeMemory(_device, memories[i], nullptr); }
		}
		slot.xBuffer = slot.mBuffer = slot.prevBuffer = slot.outBuffer = VK_NULL_HANDLE;
		slot.xMemory = slot.mMemory = slot.prevMemory = slot.outMemory = VK_NULL_HANDLE;

		if (slot.event != VK_NULL_HANDLE)
		{
			_vk->vkDestroyEvent(_device, slot.event, nullptr);
			slot.event = VK_NULL_HANDLE;
		}
		slot.inFlight = false;
	}

	_dumpResourcesCreated = false;
}

bool NeuralSuperResolution::buildDumpResourcesIfNeeded()
{
	if (_dumpResourcesCreated) { return true; }
	if (_dumpResourcesFailed) { return false; }
	buildDumpResources();
	return _dumpResourcesCreated;
}

void NeuralSuperResolution::recordDumpCopies(VkCommandBuffer commandBuffer, uint32_t commandBufferIndex)
{
	if (!buildDumpResourcesIfNeeded())
	{
		_dumpSessionDropped += 1;
		return;
	}

	int32_t slotIndex = -1;
	for (uint32_t i = 0; i < DumpSlotCount; ++i)
	{
		if (!_dumpSlot[i].inFlight)
		{
			slotIndex = static_cast<int32_t>(i);
			break;
		}
	}

	if (slotIndex < 0)
	{
		_dumpSessionDropped += 1;
		std::string message = "WARNING: NSR dump: all " + std::to_string(DumpSlotCount) + " staging slots busy, frame dropped.";
		logMessage(message.c_str());
		return;
	}

	DumpSlot& slot = _dumpSlot[slotIndex];
	slot.inFlight = true;

	char dirName[64] = {};
	std::snprintf(dirName, sizeof(dirName), "frame_%04u", _dumpSessionQueued + 1);
	slot.frameDir = _dumpSessionDir + "/" + dirName;

	//! Exactly the values frameUpdate() wrote to the per-swapchain-index buffer. Fall back to the negated DynamicMap values
	//! (the same source frameUpdate() reads) if the persistent mapping is not available
	float jitterVertical, jitterHorizontal;
	if ((_vectorJitterBufferMapped.size() > commandBufferIndex) && (_vectorJitterBufferMapped[commandBufferIndex] != nullptr))
	{
		const float* jitter = reinterpret_cast<const float*>(_vectorJitterBufferMapped[commandBufferIndex]);
		jitterVertical   = jitter[0];
		jitterHorizontal = jitter[1];
	}
	else
	{
		jitterVertical   = -_dynamicMap->getValue("jitterY", 0.0f);
		jitterHorizontal = -_dynamicMap->getValue("jitterX", 0.0f);
	}
	slot.jitterVertical = jitterVertical;
	slot.jitterHorizontal = jitterHorizontal;

	const bool appHistoryImage = (_vectorVectorInputImage.size() > commandBufferIndex) &&
		(_vectorVectorInputImage[commandBufferIndex].size() > 3) &&
		(_vectorVectorInputImage[commandBufferIndex][3] != VK_NULL_HANDLE);
	const bool hasHistoryImage = _historyInitialized ? (_historyCurrentReadImage != VK_NULL_HANDLE) : appHistoryImage;
	const VkImage historyImage = _historyInitialized ? _historyCurrentReadImage :
		(appHistoryImage ? _vectorVectorInputImage[commandBufferIndex][3] : VK_NULL_HANDLE);

	//! Describe, for meta.json, exactly which image is bound as sr_prev this frame
	std::string historyDescription;
	if (_historyInitialized)
	{
		if (historyImage == _historyNeutralImage)
		{
			historyDescription = "neutral black image (camera cut)";
		}
		else
		{
			int32_t readSlot = -1;
			for (uint32_t s = 0; s < HistoryRingSize; ++s)
			{
				if (_historyImage[s] == historyImage) { readSlot = static_cast<int32_t>(s); break; }
			}
			char buffer[128] = {};
			std::snprintf(buffer, sizeof(buffer), "history ring slot %d (previous NSR output, closed loop)", readSlot);
			historyDescription = buffer;
		}
	}
	else if (appHistoryImage)
	{
		historyDescription = "application-provided input image 3 (static history path)";
	}
	else
	{
		historyDescription = "not provided (skipped)";
	}
	slot.metaJson = buildMetaJson(_dumpSessionQueued + 1, slot.jitterVertical, slot.jitterHorizontal, historyDescription);

	const VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

	// Packed input image (GENERAL) and the image bound as sr_prev (SHADER_READ_ONLY_OPTIMAL) to transfer source
	VkImageMemoryBarrier imageBefore[2] = {};
	imageBefore[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	imageBefore[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
	imageBefore[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	imageBefore[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
	imageBefore[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
	imageBefore[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	imageBefore[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	imageBefore[0].image = _vectorPackedInputImage[commandBufferIndex];
	imageBefore[0].subresourceRange = range;

	uint32_t imageBeforeCount = 1;
	if (hasHistoryImage)
	{
		imageBefore[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		imageBefore[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
		imageBefore[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		imageBefore[1].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		imageBefore[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		imageBefore[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		imageBefore[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		imageBefore[1].image = historyImage;
		imageBefore[1].subresourceRange = range;
		imageBeforeCount = 2;
	}

	VkBufferMemoryBarrier bufferBefore[6] = {};
	bufferBefore[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
	bufferBefore[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
	bufferBefore[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	bufferBefore[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	bufferBefore[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	bufferBefore[0].buffer = _vectorMotionBuffer[commandBufferIndex];
	bufferBefore[0].offset = 0;
	bufferBefore[0].size = VK_WHOLE_SIZE;

	bufferBefore[1] = bufferBefore[0];
	bufferBefore[1].buffer = _vectorOutputBuffer[commandBufferIndex];

	const VkBuffer stagingBuffers[4] = { slot.xBuffer, slot.mBuffer, slot.prevBuffer, slot.outBuffer };
	for (int i = 0; i < 4; ++i)
	{
		bufferBefore[2 + i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
		bufferBefore[2 + i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		bufferBefore[2 + i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		bufferBefore[2 + i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		bufferBefore[2 + i].buffer = stagingBuffers[i];
		bufferBefore[2 + i].offset = 0;
		bufferBefore[2 + i].size = VK_WHOLE_SIZE;
	}

	_vk->vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
		0, nullptr, 6, bufferBefore, imageBeforeCount, imageBefore);

	VkBufferImageCopy xCopy = {};
	xCopy.bufferRowLength = ShaderWidth;
	xCopy.bufferImageHeight = ShaderHeight;
	xCopy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	xCopy.imageExtent = { ShaderWidth, ShaderHeight, 1 };
	_vk->vkCmdCopyImageToBuffer(commandBuffer, _vectorPackedInputImage[commandBufferIndex], VK_IMAGE_LAYOUT_GENERAL, slot.xBuffer, 1, &xCopy);

	if (hasHistoryImage)
	{
		VkBufferImageCopy prevCopy = {};
		prevCopy.bufferRowLength = ShaderOutputWidth;
		prevCopy.bufferImageHeight = ShaderOutputHeight;
		prevCopy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		prevCopy.imageExtent = { ShaderOutputWidth, ShaderOutputHeight, 1 };
		_vk->vkCmdCopyImageToBuffer(commandBuffer, historyImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot.prevBuffer, 1, &prevCopy);
	}

	const VkBufferCopy mCopy = { 0, 0, static_cast<VkDeviceSize>(DumpMBytes) };
	_vk->vkCmdCopyBuffer(commandBuffer, _vectorMotionBuffer[commandBufferIndex], slot.mBuffer, 1, &mCopy);
	const VkBufferCopy outCopy = { 0, 0, static_cast<VkDeviceSize>(DumpHRBytes) };
	_vk->vkCmdCopyBuffer(commandBuffer, _vectorOutputBuffer[commandBufferIndex], slot.outBuffer, 1, &outCopy);

	// Restore the packed input / motion / output / sr_prev states (the rest of the command flow is unchanged)
	VkImageMemoryBarrier imageAfter[2] = {};
	imageAfter[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	imageAfter[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	imageAfter[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	imageAfter[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
	imageAfter[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
	imageAfter[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	imageAfter[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	imageAfter[0].image = _vectorPackedInputImage[commandBufferIndex];
	imageAfter[0].subresourceRange = range;

	uint32_t imageAfterCount = 1;
	if (hasHistoryImage)
	{
		imageAfter[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		imageAfter[1].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		imageAfter[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		imageAfter[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		imageAfter[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		imageAfter[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		imageAfter[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		imageAfter[1].image = historyImage;
		imageAfter[1].subresourceRange = range;
		imageAfterCount = 2;
	}

	VkBufferMemoryBarrier bufferAfter[2] = {};
	bufferAfter[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
	bufferAfter[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	bufferAfter[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	bufferAfter[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	bufferAfter[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	bufferAfter[0].buffer = _vectorMotionBuffer[commandBufferIndex];
	bufferAfter[0].offset = 0;
	bufferAfter[0].size = VK_WHOLE_SIZE;

	bufferAfter[1] = bufferAfter[0];
	bufferAfter[1].buffer = _vectorOutputBuffer[commandBufferIndex];

	//! The host reads the staging buffers once the completion event is set
	VkMemoryBarrier hostBarrier = {};
	hostBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	hostBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	hostBarrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;

	_vk->vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0,
		1, &hostBarrier, 2, bufferAfter, imageAfterCount, imageAfter);
	_vk->vkCmdSetEvent(commandBuffer, slot.event, VK_PIPELINE_STAGE_TRANSFER_BIT);

	_dumpSessionQueued += 1;
}

void NeuralSuperResolution::startDumpWorker()
{
	if (_dumpWorker.joinable()) { return; }
	_dumpWorkerStop = false;
	_dumpWorker = std::thread([this]()
	{
		for (;;)
		{
			DumpedFrame frame;
			{
				std::unique_lock<std::mutex> lock(_dumpWriteMutex);
				_dumpWriteCondition.wait(lock, [this]() { return _dumpWorkerStop || !_dumpWriteQueue.empty(); });
				if (_dumpWorkerStop && _dumpWriteQueue.empty()) { return; }
				frame = std::move(_dumpWriteQueue.front());
				_dumpWriteQueue.pop();
			}
			if (writeDumpFrame(frame))
			{
				_dumpSessionWritten += 1;
			}
		}
	});
}

void NeuralSuperResolution::stopDumpWorker()
{
	if (_dumpWorker.joinable())
	{
		{
			std::lock_guard<std::mutex> lock(_dumpWriteMutex);
			_dumpWorkerStop = true;
		}
		_dumpWriteCondition.notify_all();
		_dumpWorker.join();
	}
}

bool NeuralSuperResolution::writeDumpFrame(const DumpedFrame& frame)
{
	createDirectoriesRecursive(frame.frameDir);
	const size_t LRPixels = 960 * 540;

	//! rgb.tga: packed input RGB. A is forced to 255 here (mirror the UE5 reference)
	std::vector<unsigned char> rgb = frame.x;
	for (size_t i = 3; i < rgb.size(); i += 4) { rgb[i] = 255; }

	//! depth.tga: packed input A channel, 8-bit grey
	std::vector<unsigned char> depth(LRPixels);
	for (size_t p = 0; p < LRPixels; ++p) { depth[p] = frame.x[p * 4 + 3]; }

	//! motion.tga: motion buffer (f32 [2][540][960]) as 8-bit RGBA: R = horizontal / 1920, G = vertical / 1080
	std::vector<unsigned char> motionTga(LRPixels * 4);
	const float* m = reinterpret_cast<const float*>(frame.m.data());
	const size_t mPixels = 540 * 960;
	for (size_t p = 0; p < mPixels; ++p)
	{
		const float vertical = m[p];             //!< motion[0][y][x]
		const float horizontal = m[mPixels + p]; //!< motion[1][y][x]
		motionTga[p * 4 + 0] = static_cast<unsigned char>(std::min(1.0f, std::max(0.0f, horizontal / 1920.0f)) * 255.0f);
		motionTga[p * 4 + 1] = static_cast<unsigned char>(std::min(1.0f, std::max(0.0f, vertical / 1080.0f)) * 255.0f);
		motionTga[p * 4 + 2] = 0;
		motionTga[p * 4 + 3] = 255;
	}

	//! sr_prev.tga / sdk_output.tga: the shader only uses RGB; A is forced to 255 for safety
	std::vector<unsigned char> prev = frame.prev;
	std::vector<unsigned char> out = frame.out;
	for (size_t i = 3; i < prev.size(); i += 4) { prev[i] = 255; }
	for (size_t i = 3; i < out.size(); i += 4) { out[i] = 255; }

	bool ok = true;
	ok &= writeTgaFile(frame.frameDir + "/rgb.tga", 960, 540, rgb, 4);
	ok &= writeTgaFile(frame.frameDir + "/depth.tga", 960, 540, depth, 1);
	ok &= writeTgaFile(frame.frameDir + "/motion.tga", 960, 540, motionTga, 4);
	ok &= writeTgaFile(frame.frameDir + "/sr_prev.tga", 1920, 1080, prev, 4);
	ok &= writeTgaFile(frame.frameDir + "/sdk_output.tga", 1920, 1080, out, 4);

	//! motion.bin: raw little-endian f32 [2][540][960], exactly the motion buffer
	ok &= writeRawFile(frame.frameDir + "/motion.bin", frame.m.data(), frame.m.size());

	char jitterBuffer[160] = {};
	std::snprintf(jitterBuffer, sizeof(jitterBuffer), "# NSR jitter: vertical horizontal\n%.10f %.10f\n",
		frame.jitterVertical, frame.jitterHorizontal);
	ok &= writeRawFile(frame.frameDir + "/jitter.txt", jitterBuffer, std::strlen(jitterBuffer));

	ok &= writeRawFile(frame.frameDir + "/meta.json", frame.metaJson.data(), frame.metaJson.size());

	if (!ok)
	{
		std::string message = "ERROR: NSR dump: failed to write some files in " + frame.frameDir;
		logMessage(message.c_str());
	}

	return ok;
}

std::string NeuralSuperResolution::buildMetaJson(uint32_t frameNumber, float jitterVertical, float jitterHorizontal,
	const std::string& historyDescription) const
{
	//! NOTE: adjacent string literals are concatenated by the compiler, so every long JSON string value below is a
	//! single line in the output (no embedded quotes/newlines -> valid JSON). '%' in text must be written as "%%".
	char buffer[4096] = {};
	std::snprintf(buffer, sizeof(buffer),
		"{\n"
		"  \"frame_number\": %u,\n"
		"  \"temporal_jitter_pixels_raw\": { \"x\": %.10f, \"y\": %.10f },\n"
		"  \"jitter_mapping\": \"the scene is shifted by +J pixels (Halton(i+1, base) - 0.5, 32-frame "
		"sequence - the engine's r.TemporalAASamples=8 scaled by 1/(0.5)^2 for a 50%% TemporalUpscale view, "
		"; the shader buffer receives -J (negation of both axes, j[0]=vertical, "
		"j[1]=horizontal), (shader = -TemporalJitterPixels)\",\n"
		"  \"jitter_sent_to_shader\": { \"vertical\": %.10f, \"horizontal\": %.10f },\n"
		"  \"input_size\": { \"width\": 960, \"height\": 540 },\n"
		"  \"output_size\": { \"width\": 1920, \"height\": 1080 },\n"
		"  \"sr_prev\": \"%s\",\n"
		"  \"history_scheme\": \"library-owned 8-slot 1920x1080 history ring, closed loop (the previous NSR output is the "
		"next frame's sr_prev; neutral black image on a camera cut), mirrors the UE5 reference\",\n"
		"  \"notes\": \"SDK input-frame dump. The image bound as sr_prev is %s. "
		"Jitter: the scene is shifted by +J pixels (the raw value above, Halton - 0.5, 32-frame sequence "
		"mirroring the engine's TemporalUpscale mode); the NSR buffer receives -J (the jitter_sent_to_shader "
		"values, negation of both axes). Depth: the packed input's alpha is 1.0 - d, d = forward Vulkan depth "
		"read through a depth-aspect-only view (0 = near, 1 = far/sky).  "
		"Motion: the buffer holds absolute high-resolution previous-frame pixel "
		"positions, m[0]=vertical, m[1]=horizontal (top-left subpixel index convention: "
		"m = 2 * (gl_FragCoord - 0.5) + HR motion, i.e. PrevUV * HR - 1; a "
		"static pixel fx has m = 2 * fx); sky pixels are reprojected as points at infinity (camera "
		"rotation only, as ClipToPrevClip at DeviceZ = 0); zero motion when the previous frame's clip "
		"w <= 0 (the w > 0 guard).\"\n"
		"}\n",
		frameNumber,
		-jitterHorizontal, -jitterVertical,
		jitterVertical, jitterHorizontal,
		historyDescription.c_str(),
		historyDescription.c_str());
	return buffer;
}

void NeuralSuperResolution::buildHistoryResources()
{
	VkPhysicalDeviceMemoryProperties memoryProperties = {};
	_vkInstance->vkGetPhysicalDeviceMemoryProperties(_physicalDevice, &memoryProperties);

	//! One 1920x1080 R8G8B8A8 image + view: memory allocated and bound, or false on any failure (partial
	//! cleanup done by the caller through destroyHistoryResources())
	auto createHistoryImage = [this, &memoryProperties](VkImage& image, VkDeviceMemory& memory, VkImageView& view) -> bool
	{
		VkImageCreateInfo imageCreateInfo = {};
		imageCreateInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		imageCreateInfo.imageType = VK_IMAGE_TYPE_2D;
		imageCreateInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
		imageCreateInfo.extent = { ShaderOutputWidth, ShaderOutputHeight, 1 };
		imageCreateInfo.mipLevels = 1;
		imageCreateInfo.arrayLayers = 1;
		imageCreateInfo.samples = VK_SAMPLE_COUNT_1_BIT;
		imageCreateInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
		//! TRANSFER_SRC: the slot is read by the input-frame dump copy; TRANSFER_DST: the slot is written
		//! by the per-frame vkCmdCopyBufferToImage (mirrors the UE5 reference)
		imageCreateInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		imageCreateInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		imageCreateInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		if (_vk->vkCreateImage(_device, &imageCreateInfo, nullptr, &image) != VK_SUCCESS) { return false; }

		VkMemoryRequirements memoryRequirements = {};
		_vk->vkGetImageMemoryRequirements(_device, image, &memoryRequirements);
		const int memoryType = _vulkanResourceAllocator.getMemoryType(memoryRequirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, memoryProperties);
		if (memoryType < 0)
		{
			_vk->vkDestroyImage(_device, image, nullptr);
			image = VK_NULL_HANDLE;
			return false;
		}
		VkMemoryAllocateInfo memoryAllocateInfo = {};
		memoryAllocateInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		memoryAllocateInfo.allocationSize = memoryRequirements.size;
		memoryAllocateInfo.memoryTypeIndex = memoryType;
		if (_vk->vkAllocateMemory(_device, &memoryAllocateInfo, nullptr, &memory) != VK_SUCCESS)
		{
			_vk->vkDestroyImage(_device, image, nullptr);
			image = VK_NULL_HANDLE;
			return false;
		}
		_vk->vkBindImageMemory(_device, image, memory, 0);

		VkImageViewCreateInfo imageViewCreateInfo = {};
		imageViewCreateInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		imageViewCreateInfo.image = image;
		imageViewCreateInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
		imageViewCreateInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
		imageViewCreateInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		if (_vk->vkCreateImageView(_device, &imageViewCreateInfo, nullptr, &view) != VK_SUCCESS)
		{
			_vk->vkFreeMemory(_device, memory, nullptr);
			_vk->vkDestroyImage(_device, image, nullptr);
			memory = VK_NULL_HANDLE;
			image = VK_NULL_HANDLE;
			return false;
		}
		return true;
	};

	bool ok = true;
	for (uint32_t i = 0; i < HistoryRingSize; ++i)
	{
		_historyImage.push_back(VK_NULL_HANDLE);
		_historyImageDeviceMemory.push_back(VK_NULL_HANDLE);
		_historyImageView.push_back(VK_NULL_HANDLE);
		ok &= createHistoryImage(_historyImage[i], _historyImageDeviceMemory[i], _historyImageView[i]);
	}
	ok &= createHistoryImage(_historyNeutralImage, _historyNeutralImageDeviceMemory, _historyNeutralImageView);

	if (!ok)
	{
		logMessage("ERROR: NSR history: could not create the history ring / neutral image - history ring disabled, "
			"falling back to the application-provided previous-frame input image.");
		destroyHistoryResources();
		return;
	}

	_historyInitialized = true;
}

void NeuralSuperResolution::destroyHistoryResources()
{
	//! Make sure no per-frame history copy (vkCmdCopyBufferToImage) is in flight before freeing the images
	_vk->vkDeviceWaitIdle(_device);

	for (size_t i = 0; i < _historyImageView.size(); ++i)
	{
		if (_historyImageView[i] != VK_NULL_HANDLE) { _vk->vkDestroyImageView(_device, _historyImageView[i], nullptr); _historyImageView[i] = VK_NULL_HANDLE; }
	}
	for (size_t i = 0; i < _historyImage.size(); ++i)
	{
		if (_historyImage[i] != VK_NULL_HANDLE) { _vk->vkDestroyImage(_device, _historyImage[i], nullptr); _historyImage[i] = VK_NULL_HANDLE; }
		if (_historyImageDeviceMemory[i] != VK_NULL_HANDLE) { _vk->vkFreeMemory(_device, _historyImageDeviceMemory[i], nullptr); _historyImageDeviceMemory[i] = VK_NULL_HANDLE; }
	}
	if (_historyNeutralImageView != VK_NULL_HANDLE) { _vk->vkDestroyImageView(_device, _historyNeutralImageView, nullptr); _historyNeutralImageView = VK_NULL_HANDLE; }
	if (_historyNeutralImage != VK_NULL_HANDLE) { _vk->vkDestroyImage(_device, _historyNeutralImage, nullptr); _historyNeutralImage = VK_NULL_HANDLE; }
	if (_historyNeutralImageDeviceMemory != VK_NULL_HANDLE) { _vk->vkFreeMemory(_device, _historyNeutralImageDeviceMemory, nullptr); _historyNeutralImageDeviceMemory = VK_NULL_HANDLE; }

	_historyImage.clear();
	_historyImageDeviceMemory.clear();
	_historyImageView.clear();
	_historyInitialized = false;
}

void NeuralSuperResolution::buildSampler()
{
	VkSamplerCreateInfo samplerCreateInfo = {};
	samplerCreateInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
	samplerCreateInfo.magFilter = VK_FILTER_LINEAR;
	samplerCreateInfo.minFilter = VK_FILTER_LINEAR;
	samplerCreateInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
	samplerCreateInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	samplerCreateInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	samplerCreateInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	samplerCreateInfo.maxAnisotropy = 1.0f;
	samplerCreateInfo.compareOp = VK_COMPARE_OP_NEVER;
	samplerCreateInfo.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
	samplerCreateInfo.unnormalizedCoordinates = VK_TRUE;
	assertFunctionResult(_vk->vkCreateSampler(_device, &samplerCreateInfo, nullptr, &_sampler), "ERROR: vkCreateSampler.\n");
}

void NeuralSuperResolution::buildDescriptorSetLayouts()
{
	const VkDescriptorSetLayoutBinding mainBindings[] = {
		{ 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
		{ 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
		{ 4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
		{ 5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
		{ 6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
		{ 7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
		{ 8, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
		{ 9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr }
	};
	const VkDescriptorSetLayoutBinding preprocessBindings[] = {
		{ 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
		{ 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
		{ 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
		{ 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
		{ 4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr }
	};
	const VkDescriptorSetLayoutBinding outputBindings[] = {
		{ 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
		{ 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr }
	};

	const VkDescriptorSetLayoutBinding* bindings[] = { mainBindings, preprocessBindings, outputBindings };
	const uint32_t bindingCounts[] = { 8, 5, 2 };
	_vectorDescriptorSetLayout.resize(3);
	for (uint32_t i = 0; i < 3; ++i)
	{
		VkDescriptorSetLayoutCreateInfo createInfo = {};
		createInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		createInfo.bindingCount = bindingCounts[i];
		createInfo.pBindings = bindings[i];
		assertFunctionResult(_vk->vkCreateDescriptorSetLayout(_device, &createInfo, nullptr, &_vectorDescriptorSetLayout[i]),
			"ERROR: vkCreateDescriptorSetLayout.\n");
	}
}

void NeuralSuperResolution::allocateDescriptorSets()
{
	_vectorDescriptorSet.resize(_numberCommandBuffer);
	_vectorPreprocessDescriptorSet.resize(_numberCommandBuffer);
	_vectorOutputDescriptorSet.resize(_numberCommandBuffer);

	for (uint32_t i = 0; i < _numberCommandBuffer; ++i)
	{
		const VkDescriptorSetLayout layouts[] = {
			_vectorDescriptorSetLayout[0], _vectorDescriptorSetLayout[1], _vectorDescriptorSetLayout[2]
		};
		VkDescriptorSet sets[3] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
		VkDescriptorSetAllocateInfo allocateInfo = {};
		allocateInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		allocateInfo.descriptorPool = _descriptorPool;
		allocateInfo.descriptorSetCount = 3;
		allocateInfo.pSetLayouts = layouts;
		assertFunctionResult(_vk->vkAllocateDescriptorSets(_device, &allocateInfo, sets), "ERROR: vkAllocateDescriptorSets.\n");
		_vectorDescriptorSet[i] = sets[0];
		_vectorPreprocessDescriptorSet[i] = sets[1];
		_vectorOutputDescriptorSet[i] = sets[2];
	}
}

void NeuralSuperResolution::updateDescriptorSets()
{
	const VkBuffer residualWeightsBuffer = _vectorBuffer[0];
	const VkBuffer firstLayerWeightsBuffer = _vectorBuffer[1];
	const VkBuffer hybridWeightsBuffer = _vectorBuffer[2];

	for (uint32_t i = 0; i < _numberCommandBuffer; ++i)
	{
		VkDescriptorBufferInfo mainBufferInfos[6] = {};
		mainBufferInfos[0] = { residualWeightsBuffer, 0, VK_WHOLE_SIZE };
		mainBufferInfos[1] = { firstLayerWeightsBuffer, 0, VK_WHOLE_SIZE };
		mainBufferInfos[2] = { _vectorJitterBuffer[i], 0, VK_WHOLE_SIZE };
		mainBufferInfos[3] = { _vectorMotionBuffer[i], 0, VK_WHOLE_SIZE };
		mainBufferInfos[4] = { _vectorOutputBuffer[i], 0, VK_WHOLE_SIZE };
		mainBufferInfos[5] = { hybridWeightsBuffer, 0, VK_WHOLE_SIZE };

		//! sr_prev (binding 6): the library-owned history ring when available - slot 7 here, the black-filled
		//! slot frame 0 will read; frameUpdate() rewrites this binding with the correct slot (or the neutral
		//! image) every frame. Falls back to the application-provided input image 3 when the ring is disabled.
		VkImageView historyView = VK_NULL_HANDLE;
		if (_historyInitialized)
		{
			historyView = _historyImageView[HistoryRingSize - 1];
		}
		else if (_vectorVectorInputImageView[i].size() > 3)
		{
			historyView = _vectorVectorInputImageView[i][3];
		}

		VkDescriptorImageInfo mainImageInfos[2] = {};
		mainImageInfos[0] = { _sampler, historyView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
		mainImageInfos[1] = { _sampler, _vectorPackedInputImageView[i], VK_IMAGE_LAYOUT_GENERAL };

		const uint32_t mainBindings[] = { 0, 3, 4, 5, 7, 9 };
		VkWriteDescriptorSet mainWrites[8] = {};
		uint32_t writeCount = 0;
		for (uint32_t j = 0; j < 6; ++j)
		{
			mainWrites[writeCount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			mainWrites[writeCount].dstSet = _vectorDescriptorSet[i];
			mainWrites[writeCount].descriptorCount = 1;
			mainWrites[writeCount].dstBinding = mainBindings[j];
			mainWrites[writeCount].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			mainWrites[writeCount].pBufferInfo = &mainBufferInfos[j];
			++writeCount;
		}
		if (historyView != VK_NULL_HANDLE)
		{
			mainWrites[writeCount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			mainWrites[writeCount].dstSet = _vectorDescriptorSet[i];
			mainWrites[writeCount].descriptorCount = 1;
			mainWrites[writeCount].dstBinding = 6;
			mainWrites[writeCount].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			mainWrites[writeCount].pImageInfo = &mainImageInfos[0];
			++writeCount;
		}
		mainWrites[writeCount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		mainWrites[writeCount].dstSet = _vectorDescriptorSet[i];
		mainWrites[writeCount].descriptorCount = 1;
		mainWrites[writeCount].dstBinding = 8;
		mainWrites[writeCount].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		mainWrites[writeCount].pImageInfo = &mainImageInfos[1];
		++writeCount;
		_vk->vkUpdateDescriptorSets(_device, writeCount, mainWrites, 0, nullptr);

		VkDescriptorImageInfo preprocessImageInfos[4] = {};
		preprocessImageInfos[0] = { _sampler, _vectorVectorInputImageView[i][0], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
		preprocessImageInfos[1] = { _sampler, _vectorVectorInputImageView[i][1], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
		preprocessImageInfos[2] = { _sampler, _vectorVectorInputImageView[i][2], VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL };
		preprocessImageInfos[3] = { VK_NULL_HANDLE, _vectorPackedInputImageView[i], VK_IMAGE_LAYOUT_GENERAL };
		VkDescriptorBufferInfo preprocessBufferInfo = { _vectorMotionBuffer[i], 0, VK_WHOLE_SIZE };
		VkWriteDescriptorSet preprocessWrites[5] = {};
		for (uint32_t j = 0; j < 5; ++j)
		{
			preprocessWrites[j].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			preprocessWrites[j].dstSet = _vectorPreprocessDescriptorSet[i];
			preprocessWrites[j].descriptorCount = 1;
		}
		for (uint32_t j = 0; j < 3; ++j)
		{
			preprocessWrites[j].dstBinding = j;
			preprocessWrites[j].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			preprocessWrites[j].pImageInfo = &preprocessImageInfos[j];
		}
		preprocessWrites[3].dstBinding = 3;
		preprocessWrites[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		preprocessWrites[3].pImageInfo = &preprocessImageInfos[3];
		preprocessWrites[4].dstBinding = 4;
		preprocessWrites[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		preprocessWrites[4].pBufferInfo = &preprocessBufferInfo;
		_vk->vkUpdateDescriptorSets(_device, 5, preprocessWrites, 0, nullptr);

		VkDescriptorImageInfo outputImageInfo = { VK_NULL_HANDLE, _vectorVectorOutputImageView[i][0], VK_IMAGE_LAYOUT_GENERAL };
		VkDescriptorBufferInfo outputBufferInfo = { _vectorOutputBuffer[i], 0, VK_WHOLE_SIZE };
		VkWriteDescriptorSet outputWrites[2] = {};
		for (uint32_t j = 0; j < 2; ++j)
		{
			outputWrites[j].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			outputWrites[j].dstSet = _vectorOutputDescriptorSet[i];
			outputWrites[j].descriptorCount = 1;
		}
		outputWrites[0].dstBinding = 0;
		outputWrites[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		outputWrites[0].pBufferInfo = &outputBufferInfo;
		outputWrites[1].dstBinding = 1;
		outputWrites[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		outputWrites[1].pImageInfo = &outputImageInfo;
		_vk->vkUpdateDescriptorSets(_device, 2, outputWrites, 0, nullptr);
	}
}

void NeuralSuperResolution::buildPipelineLayouts()
{
	for (size_t i = 0; i < _vectorDescriptorSetLayout.size(); ++i)
	{
		std::vector<VkDescriptorSetLayout> layouts = { _vectorDescriptorSetLayout[i] };
		_vectorPipelineLayout.push_back(_vulkanResourceAllocator.buildPipelineLayout(layouts));
	}
}

void NeuralSuperResolution::buildBuffers()
{
	if (_imageExtent.width != ShaderWidth || _imageExtent.height != ShaderHeight)
	{
		throw std::runtime_error("Portable NSR shader requires 960x540 input images (1920x1080 output).");
	}
	if (_vectorVectorInputImageView.empty() || _vectorVectorInputImageView[0].size() < 3 ||
		_vectorVectorInputImageView[0].size() > 4 ||
		_vectorVectorOutputImageView.empty() || _vectorVectorOutputImageView[0].size() != 1)
	{
		throw std::runtime_error("Portable NSR requires color, motion and depth input images (plus an optional previous-frame "
			"image, when the library-owned history ring is not used) plus one output image.");
	}

	std::vector<unsigned char> weights;
	loadFile(assetPath(WeightsName), weights, _application);
	static const unsigned char magic[] = "NSRWEIGHTS";
	static const size_t MagicLength = 10;
	// File header: 10-byte magic "NSRWEIGHTS" + 1 reserved byte + u32 (little-endian) JSON header size.
	const size_t headerSizeOffset = MagicLength + 1;
	if (weights.size() < headerSizeOffset + sizeof(uint32_t) || std::memcmp(weights.data(), magic, MagicLength) != 0)
	{
		throw std::runtime_error("Portable NSR weights have an invalid header.");
	}

	const uint32_t headerSize = static_cast<uint32_t>(weights[headerSizeOffset]) |
		(static_cast<uint32_t>(weights[headerSizeOffset + 1]) << 8) |
		(static_cast<uint32_t>(weights[headerSizeOffset + 2]) << 16) |
		(static_cast<uint32_t>(weights[headerSizeOffset + 3]) << 24);
	if (headerSize > 0x100000)
	{
		throw std::runtime_error("Portable NSR weights have an invalid header size.");
	}
	const size_t payloadOffset = headerSizeOffset + sizeof(uint32_t) + headerSize;
	const VkDeviceSize firstLayerWeightBytes = 6 * 4 * 256 * sizeof(uint16_t);
	const VkDeviceSize hybridWeightBytes = 18 * 4 * 256 * sizeof(uint16_t);
	const VkDeviceSize residualWeightBytes = 2 * 4 * 4 * 256 * sizeof(uint16_t);
	const VkDeviceSize payloadBytes = firstLayerWeightBytes + hybridWeightBytes + residualWeightBytes;
	if (payloadOffset > weights.size() || weights.size() - payloadOffset != payloadBytes)
	{
		throw std::runtime_error("Portable NSR weights do not match the shader's packed layer dimensions.");
	}

	auto appendBuffer = [this](VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlagBits memoryFlags, void* data,
							VkBuffer& buffer, VkDeviceMemory& memory) {
		_vulkanResourceAllocator.buildBuffer(size, usage, 1, &_queueFamilyIndex, memoryFlags, data, buffer, memory);
		_vectorBuffer.push_back(buffer);
		_vectorBufferDeviceMemory.push_back(memory);
		_vectorBufferDescriptorType.push_back(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
	};

	const unsigned char* payload = weights.data() + payloadOffset;
	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	appendBuffer(residualWeightBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
		VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, const_cast<unsigned char*>(payload + firstLayerWeightBytes + hybridWeightBytes), buffer, memory);
	const VkBuffer residualWeightsBuffer = buffer;
	appendBuffer(firstLayerWeightBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
		VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, const_cast<unsigned char*>(payload), buffer, memory);
	const VkBuffer firstLayerWeightsBuffer = buffer;
	appendBuffer(hybridWeightBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
		VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, const_cast<unsigned char*>(payload + firstLayerWeightBytes), buffer, memory);
	const VkBuffer hybridWeightsBuffer = buffer;
	_vectorBuffer[0] = residualWeightsBuffer;
	_vectorBuffer[1] = firstLayerWeightsBuffer;
	_vectorBuffer[2] = hybridWeightsBuffer;

	_vectorJitterBuffer.resize(_numberCommandBuffer);
	_vectorJitterBufferDeviceMemory.resize(_numberCommandBuffer);
	_vectorMotionBuffer.resize(_numberCommandBuffer);
	_vectorOutputBuffer.resize(_numberCommandBuffer);
	_vectorPackedInputImage.resize(_numberCommandBuffer, VK_NULL_HANDLE);
	_vectorPackedInputImageDeviceMemory.resize(_numberCommandBuffer, VK_NULL_HANDLE);
	_vectorPackedInputImageView.resize(_numberCommandBuffer, VK_NULL_HANDLE);

	VkPhysicalDeviceMemoryProperties memoryProperties = {};
	_vkInstance->vkGetPhysicalDeviceMemoryProperties(_physicalDevice, &memoryProperties);
	for (uint32_t i = 0; i < _numberCommandBuffer; ++i)
	{
		const float initialJitter[2] = { 0.0f, 0.0f };
		appendBuffer(sizeof(initialJitter), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
			const_cast<float*>(initialJitter), _vectorJitterBuffer[i], _vectorJitterBufferDeviceMemory[i]);
		appendBuffer(2 * ShaderWidth * ShaderHeight * sizeof(float), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
			VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, nullptr, _vectorMotionBuffer[i], memory);
		appendBuffer(ShaderOutputWidth * ShaderOutputHeight * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
			VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, nullptr, _vectorOutputBuffer[i], memory);

		VkImageCreateInfo imageCreateInfo = {};
		imageCreateInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		imageCreateInfo.imageType = VK_IMAGE_TYPE_2D;
		imageCreateInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
		imageCreateInfo.extent = { ShaderWidth, ShaderHeight, 1 };
		imageCreateInfo.mipLevels = 1;
		imageCreateInfo.arrayLayers = 1;
		imageCreateInfo.samples = VK_SAMPLE_COUNT_1_BIT;
		imageCreateInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
		imageCreateInfo.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
		imageCreateInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		assertFunctionResult(_vk->vkCreateImage(_device, &imageCreateInfo, nullptr, &_vectorPackedInputImage[i]), "ERROR: vkCreateImage.\n");

		VkMemoryRequirements memoryRequirements = {};
		_vk->vkGetImageMemoryRequirements(_device, _vectorPackedInputImage[i], &memoryRequirements);
		const int memoryType = _vulkanResourceAllocator.getMemoryType(
			memoryRequirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, memoryProperties);
		VkMemoryAllocateInfo memoryAllocateInfo = {};
		memoryAllocateInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		memoryAllocateInfo.allocationSize = memoryRequirements.size;
		memoryAllocateInfo.memoryTypeIndex = memoryType;
		assertFunctionResult(_vk->vkAllocateMemory(_device, &memoryAllocateInfo, nullptr, &_vectorPackedInputImageDeviceMemory[i]),
			"ERROR: vkAllocateMemory.\n");
		assertFunctionResult(_vk->vkBindImageMemory(_device, _vectorPackedInputImage[i], _vectorPackedInputImageDeviceMemory[i], 0),
			"ERROR: vkBindImageMemory.\n");

		VkImageViewCreateInfo imageViewCreateInfo = {};
		imageViewCreateInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		imageViewCreateInfo.image = _vectorPackedInputImage[i];
		imageViewCreateInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
		imageViewCreateInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
		imageViewCreateInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		assertFunctionResult(_vk->vkCreateImageView(_device, &imageViewCreateInfo, nullptr, &_vectorPackedInputImageView[i]),
			"ERROR: vkCreateImageView.\n");
	}

	// Keep the per-swapchain-index host-visible jitter buffers mapped so the input-frame dump can read exactly the
	// values written to the shader by frameUpdate(), which writes straight into this persistent mapping when it is
	// available (falling back to the map/write/unmap path otherwise)
	_vectorJitterBufferMapped.resize(_numberCommandBuffer, nullptr);
	for (uint32_t i = 0; i < _numberCommandBuffer; ++i)
	{
		assertFunctionResult(_vk->vkMapMemory(_device, _vectorJitterBufferDeviceMemory[i], 0, sizeof(float) * 2, 0, &_vectorJitterBufferMapped[i]),
			"ERROR: vkMapMemory (jitter buffer).\n");
	}

	//! Created before the init command buffer so the one-time black fill can be recorded into it.
	buildHistoryResources();

	VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
	VkCommandBufferAllocateInfo commandBufferAllocateInfo = {};
	commandBufferAllocateInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	commandBufferAllocateInfo.commandPool = _commandPool;
	commandBufferAllocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	commandBufferAllocateInfo.commandBufferCount = 1;
	assertFunctionResult(_vk->vkAllocateCommandBuffers(_device, &commandBufferAllocateInfo, &commandBuffer), "ERROR: vkAllocateCommandBuffers.\n");

	VkCommandBufferBeginInfo beginInfo = {};
	beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	assertFunctionResult(_vk->vkBeginCommandBuffer(commandBuffer, &beginInfo), "ERROR: vkBeginCommandBuffer.\n");
	std::vector<VkImageMemoryBarrier> imageBarriers(_numberCommandBuffer);
	for (uint32_t i = 0; i < _numberCommandBuffer; ++i)
	{
		imageBarriers[i] = {};
		imageBarriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		imageBarriers[i].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
		imageBarriers[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		imageBarriers[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
		imageBarriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		imageBarriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		imageBarriers[i].image = _vectorPackedInputImage[i];
		imageBarriers[i].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	}
	_vk->vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
		0, nullptr, 0, nullptr, static_cast<uint32_t>(imageBarriers.size()), imageBarriers.data());

	//! One-time black fill of the 8 rotating history slots and the neutral image
	//! Ring protocol: every slot ends  every frame in SHADER_READ_ONLY, so after the fill
	//! each image is transitioned to that layout and per-frame reads need no extra barrier.
	if (_historyInitialized)
	{
		VkImage historyImages[HistoryRingSize + 1];
		for (uint32_t i = 0; i < HistoryRingSize; ++i) { historyImages[i] = _historyImage[i]; }
		historyImages[HistoryRingSize] = _historyNeutralImage;

		std::vector<VkImageMemoryBarrier> historyFillBarriers(HistoryRingSize + 1);
		for (uint32_t i = 0; i <= HistoryRingSize; ++i)
		{
			historyFillBarriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			//! vkCmdClearColorImage is a TRANSFER operation: the barriers around it must use the transfer stage/access
			//! (as the reference does), otherwise the clear is not ordered against the layout transitions
			historyFillBarriers[i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			historyFillBarriers[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			historyFillBarriers[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
			historyFillBarriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			historyFillBarriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			historyFillBarriers[i].image = historyImages[i];
			historyFillBarriers[i].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		}
		_vk->vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
			0, nullptr, 0, nullptr, static_cast<uint32_t>(historyFillBarriers.size()), historyFillBarriers.data());

		const VkClearColorValue black = { { 0.0f, 0.0f, 0.0f, 1.0f } };
		for (uint32_t i = 0; i <= HistoryRingSize; ++i)
		{
			const VkImageSubresourceRange historyRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
			_vk->vkCmdClearColorImage(commandBuffer, historyImages[i], VK_IMAGE_LAYOUT_GENERAL, &black, 1, &historyRange);
		}

		std::vector<VkImageMemoryBarrier> historyRestoreBarriers(HistoryRingSize + 1);
		for (uint32_t i = 0; i <= HistoryRingSize; ++i)
		{
			historyRestoreBarriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			historyRestoreBarriers[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			historyRestoreBarriers[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
			historyRestoreBarriers[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
			historyRestoreBarriers[i].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			historyRestoreBarriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			historyRestoreBarriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			historyRestoreBarriers[i].image = historyImages[i];
			historyRestoreBarriers[i].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		}
		_vk->vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
			0, nullptr, 0, nullptr, static_cast<uint32_t>(historyRestoreBarriers.size()), historyRestoreBarriers.data());
	}
	assertFunctionResult(_vk->vkEndCommandBuffer(commandBuffer), "ERROR: vkEndCommandBuffer.\n");

	VkSubmitInfo submitInfo = {};
	submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	submitInfo.commandBufferCount = 1;
	submitInfo.pCommandBuffers = &commandBuffer;
	assertFunctionResult(_vk->vkQueueSubmit(_queue, 1, &submitInfo, VK_NULL_HANDLE), "ERROR: vkQueueSubmit.\n");
	assertFunctionResult(_vk->vkQueueWaitIdle(_queue), "ERROR: vkQueueWaitIdle.\n");
	_vk->vkFreeCommandBuffers(_device, _commandPool, 1, &commandBuffer);

}

void NeuralSuperResolution::buildPipelines()
{
	_vectorPipeline.push_back(_vulkanResourceAllocator.buildComputePipeline(_vectorPipelineLayout[0], assetPath(PortableShaderName)));
	_vectorPipeline.push_back(_vulkanResourceAllocator.buildComputePipeline(_vectorPipelineLayout[1], assetPath(PreprocessShaderName)));
	_vectorPipeline.push_back(_vulkanResourceAllocator.buildComputePipeline(_vectorPipelineLayout[2], assetPath(OutputShaderName)));
}

} // namespace pvr
