/*!
\brief SPH fluid simulation on the GPU
\file VulkanSPHFluidSimulation.cpp
\author PowerVR by Imagination, Developer Technology Team
\copyright Copyright (c) Imagination Technologies Limited.
*/
#include "PVRShell/PVRShell.h"
#include "PVRUtils/PVRUtilsVk.h"

/// <summary>Index to bind the attributes to vertex shaders.</summary>
namespace Attributes
{
	enum Enum
	{
		VertexArray = 0,
		NormalArray = 1,
		TexCoordArray = 2,
	};
}

/// <summary>Vertex shader used by the graphics part for drawing the particles.</summary>
const char FragShaderSphereSrcFile[] = "FragShaderSphere.fsh.spv";

/// <summary>Fragment shader used by the graphics part for drawing the particles.</summary>
const char VertShaderSphereSrcFile[] = "VertShaderSphere.vsh.spv";

/// <summary>One of the three compute shaders used for the particle simulation.</summary>
const char ComputeDensityPressureUpdate[] = "densityPressureUpdate.csh.spv";

/// <summary>One of the three compute shaders used for the particle simulation.</summary>
const char AccelerationUpdate[] = "accelerationUpdate.csh.spv";

/// <summary>One of the three compute shaders used for the particle simulation.</summary>
const char PositionUpdate[] = "positionUpdate.csh.spv";

/// <summary>Compute shader that counts how many particles fall into each uniform grid cell.</summary>
const char CountCells[] = "countCells.csh.spv";

/// <summary>Compute shader that computes the exclusive prefix sum of the per-cell particle counts.</summary>
const char PrefixSum[] = "prefixSum.csh.spv";

/// <summary>Compute shader that scatters particle indices into their grid cell slots (counting sort).</summary>
const char ScatterParticles[] = "scatterParticles.csh.spv";

/// <summary>POD scene file with the sphere model used to draw the particles.</summary>
const char SphereModelFile[] = "sphere.pod";

/// <summary>The particles are displayed on a tri-dimensional grid, and this value represents the number of particles for the x dimension.</summary>
const uint32_t numberParticlesPerDimensionX = 32;

/// <summary>The particles are displayed on a tri-dimensional grid, and this value represents the number of particles for the y dimension.</summary>
const uint32_t numberParticlesPerDimensionY = 8;

/// <summary>The particles are displayed on a tri-dimensional grid, and this value represents the number of particles for the z dimension.</summary>
const uint32_t numberParticlesPerDimensionZ = 16;

/// <summary>The total number of particles is the amount of particles per dimension to the power of three.</summary>
const uint32_t numberParticles = numberParticlesPerDimensionX * numberParticlesPerDimensionY * numberParticlesPerDimensionZ;

/// <summary>Binding index used in the instanced rendering of the particles for the vertex data buffer.</summary>
const uint32_t vertexBufferBindID = 0;

/// <summary>Binding index used in the instanced rendering of the particles for the instance data buffer, which is the buffer used to store the particle simulation data.</summary>
const uint32_t instanceBufferBindID = 1;

/// <summary>Parameter used in the particle simulation for particle radius.</summary>
const float particleSimulationRadius = 0.04f;

/// <summary>Parameter used in the particle simulation for particle core radius.</summary>
const float particleSimulationCoreRadius = particleSimulationRadius * 10.0f;

/// <summary>Parameter used in the particle simulation for particle mass.</summary>
const float particleSimulationMass = 100.0f;

/// <summary>Parameter used in the particle simulation for the fluid rest density ("The density of a small portion of a fluid in a Lorentz frame in which that portion of the fluid is at rest").</summary>
const float particleSimulationFluidRestDensity = 1.0f;

/// <summary>Parameter used in the particle simulation for particle stiffness.</summary>
const float particleSimulationFluidStiffness = 0.0025f;

/// <summary>Parameter used in the particle simulation for particle viscosity.</summary>
const float particleSimulationFluidViscosity = 0.1f;

/// <summary>Parameter used in the particle simulation for particle gravity.</summary>
const glm::vec3 particleSimulationGravity = glm::vec3(0.0f, -9.8f, 0.0f);

/// <summary>Parameter used in the particle simulation for particle speed decay.</summary>
const float particleSimulationSpeedDecay = 0.8f;

/// <summary>How many second until the particle simulation bounding x limit starts to be dynamically change to animate the scene.</summary>
const float simulationTimeUntilChangingBoundingX = 10.0f;

/// <summary>How many second each animation of the bounding X limit takes.</summary>
const float boundingXAnimationTime = 3.0f;

/// <summary>Struct with all the information needed to perform the particle simulation for eacxh particle.</summary>
struct Particle
{
	glm::vec4 positionDensity; // Particle position in xyz field, particle density in w field
	glm::vec4 velocityPressure; // Particle velocity in xyz field, particle pressure in the w field
};

/// <summary>Size in bytes of the particle buffer.</summary>
const uint32_t particleSystemBufferSize = sizeof(Particle) * numberParticles;

/// <summary>Local workgroup size (x dimension) used by the per-particle and per-cell compute dispatches.</summary>
const uint32_t computeWorkgroupSize = 128;

/// <summary>Number of frame slots (fences, uniform slices, command buffers and render snapshots) that may be in flight at once. Capped at the swapchain length.</summary>
const uint32_t maxFramesInFlight = 2;

/// <summary>Struct containing all the Vulkan objects used in the sample.</summary>
struct DeviceResources
{
	/// <summary>Encapsulation of a Vulkan instance.</summary>
	pvrvk::Instance instance;

	/// <summary>Callbacks and messengers for debug messages.</summary>
	pvr::utils::DebugUtilsCallbacks debugUtilsCallbacks;

	/// <summary>Encapsulation of a Vulkan logical device.</summary>
	pvrvk::Device device;

	/// <summary>Encapsulation of a Vulkan swapchain.</summary>
	pvrvk::Swapchain swapchain;

	/// <summary>Command pool to allocate command buffers.</summary>
	pvrvk::CommandPool commandPool;

	/// <summary>Command pool created for the compute queue family, used for every command buffer submitted to the compute queue.</summary>
	pvrvk::CommandPool computeCommandPool;

	/// <summary>Graphics queue where to submit commands.</summary>
	pvrvk::Queue graphicsQueue;

	/// <summary>Compute queue where to submit commands.</summary>
	pvrvk::Queue computeQueue;

	/// <summary>vma memory allocator used to build some buffers.</summary>
	pvr::utils::vma::Allocator vmaAllocator;

	/// <summary>Per frame slot semaphore signaled when the next swap chain image has been acquired.</summary>
	std::vector<pvrvk::Semaphore> imageAcquiredSemaphores;

	/// <summary>Per swapchain image semaphore signaled by graphics and waited on by presentation. Re-acquiring an image proves its previous present finished.</summary>
	std::vector<pvrvk::Semaphore> presentationSemaphores;

	/// <summary>Per frame slot semaphore signaled when the compute command buffer with the particle simulation dispatchs have finished.</summary>
	std::vector<pvrvk::Semaphore> computeSemaphores;

	/// <summary>Per frame slot fence to wait in the host for the compute command buffers to complete execution.</summary>
	std::vector<pvrvk::Fence> computeFences;

	/// <summary>Per frame slot fence to wait in the host for the graphics command buffers to complete execution.</summary>
	std::vector<pvrvk::Fence> graphicsFences;

	/// <summary>Graphics command buffers, one per (frame slot, swapchain image) pair, indexed slot * swapchainLength + image.</summary>
	std::vector<pvrvk::CommandBuffer> graphicsCommandBuffers;

	/// <summary>Framebuffers to draw the scene used to present in the screen, one per swapchain image available.</summary>
	std::vector<pvrvk::Framebuffer> onScreenFramebuffer;

	/// <summary>Pipeline cache where to generate the graphics and compute pipelines used in the sample.</summary>
	pvrvk::PipelineCache pipelineCache;

	/// <summary>UIRenderer used to display text.</summary>
	pvr::ui::UIRenderer uiRenderer;

	/// <summary>Descriptor set layout for the compute shaders doing the particle fluid simulation.</summary>
	pvrvk::DescriptorSetLayout computeDescriptorSetLayout;

	/// <summary>Vector with all descriptor sets, recording one per swapchain, for the compute shaders doing the particle fluid simulation.</summary>
	std::vector<pvrvk::DescriptorSet> vectorComputeDescriptorSet;

	/// <summary>Descriptor pool where to get descriptor sets allocated from.</summary>
	pvrvk::DescriptorPool descriptorPool;

	/// <summary>Pipeline layout for the compute shaders doing the particle fluid simulation.</summary>
	pvrvk::PipelineLayout computePipelinelayout;

	/// <summary>Compute pipeline for one of the three shaders (density and pressure computations) used in the particle fluid simulation.</summary>
	pvrvk::ComputePipeline computePipelineDensityPressureUpdate;

	/// <summary>Compute ipeline for one of the three shaders (acceleration computations) used in the particle fluid simulation.</summary>
	pvrvk::ComputePipeline computePipelineAccelerationUpdate;

	/// <summary>Compute pipeline for one of the three shaders (position computations) used in the particle fluid simulation.</summary>
	pvrvk::ComputePipeline computePipelinePositionUpdate;

	/// <summary>Compute pipeline that counts how many particles fall into each uniform grid cell.</summary>
	pvrvk::ComputePipeline computePipelineCountCells;

	/// <summary>Compute pipeline that computes the exclusive prefix sum of the per-cell particle counts.</summary>
	pvrvk::ComputePipeline computePipelinePrefixSum;

	/// <summary>Compute pipeline that scatters particle indices into their grid cell slots (counting sort).</summary>
	pvrvk::ComputePipeline computePipelineScatterParticles;

	/// <summary>Device only memory buffer where to store all the per particle information in the particle fluid simulation.</summary>
	pvrvk::Buffer particleBuffer;

	/// <summary>Device only buffer with the number of particles in each uniform grid cell.</summary>
	pvrvk::Buffer cellCountBuffer;

	/// <summary>Device only buffer with the start offset of each uniform grid cell inside the sorted index buffer.</summary>
	pvrvk::Buffer cellStartBuffer;

	/// <summary>Device only buffer with a mutable copy of the cell start offsets used as atomic write cursors during the scatter pass.</summary>
	pvrvk::Buffer cellOffsetBuffer;

	/// <summary>Device only buffer with the particle indices sorted by grid cell (counting sort output).</summary>
	pvrvk::Buffer sortedIndicesBuffer;

	pvrvk::Buffer updatedVelocityBuffer;

	/// <summary>Device only buffer with the grid cell each particle is counted in, shared by the count, integration and scatter passes.</summary>
	pvrvk::Buffer particleCellBuffer;

	/// <summary>Per frame slot copy of the particle buffer taken at the end of that slot's compute work, read by graphics as the instance buffer.</summary>
	std::vector<pvrvk::Buffer> renderSnapshotBuffers;

	/// <summary>Buffer used in the buffer view where all the particle compute simulation scene settings are specified.</summary>
	pvrvk::Buffer computeSimulationSettingsBuffer;

	/// <summary>Buffer view where all the particle compute simulation scene settings are specified.</summary>
	pvr::utils::StructuredBufferView computeSimulationSettingsBufferView;

	/// <summary>Compute command buffers where all the commands for the compute shaders performing the particle simulation are recorded, one per frame slot.</summary>
	std::vector<pvrvk::CommandBuffer> computeCommandBuffers;

	/// <summary>Sphere 3D model vertex buffer object.</summary>
	pvrvk::Buffer sphereVertexBufferObject;

	/// <summary>Sphere 3D model index buffer object.</summary>
	pvrvk::Buffer sphereIndexBufferObject;

	/// <summary>Sphere graphics pipeline used for drawing the particles in the scene.</summary>
	pvrvk::GraphicsPipeline sphereDrawingPipeline;

	/// <summary>Descriptor set layout for the graphics part used to draw the particles in the scene.</summary>
	pvrvk::DescriptorSetLayout graphicsDescriptorSetLayout;

	/// <summary>Buffer used by the buffer view in the graphical commands used for scene particle drawing.</summary>
	pvrvk::Buffer sceneSettingsBuffer;

	/// <summary>Buffer view used in the graphical commands used for scene particle drawing.</summary>
	pvr::utils::StructuredBufferView sceneSettingsBufferView;

	/// <summary>Despriptor set used in the graphical commands for scene particle drawing.</summary>
	std::vector<pvrvk::DescriptorSet> vectorGraphicsDescriptorSet;

	/// <summary>Piepline layou used in the graphical commands for scene particle drawing.</summary>
	pvrvk::PipelineLayout graphicsPipelineLayout;

	/// <summary>Struct destructor.</summary>
	~DeviceResources()
	{
		if (device)
		{
			device->waitIdle();
			for (auto fence : graphicsFences)
			{
				if (fence) fence->wait();
			}
			for (auto fence : computeFences)
			{
				if (fence) fence->wait();
			}
		}
	}
};

/// <summary>Class implementing the Shell functions.</summary>
class VulkanSPHFluidSimulation: public pvr::Shell
{
	/// <summary>Scene with the 3D sphere model representing a particle used for drawing the particles.</summary>
	pvr::assets::ModelHandle _sphereScene;

	/// <summary>View projection matrix.</summary>
	glm::mat4 _viewProj;

	/// <summary>Frame slot used by the next frame, in [0, _framesInFlight).</summary>
	uint32_t _frameSlot;

	/// <summary>Number of frame slots, maxFramesInFlight capped at the swapchain length.</summary>
	uint32_t _framesInFlight;

	/// <summary>Graphics and compute queue family indices, referenced by buffers created with concurrent sharing.</summary>
	std::array<uint32_t, 2> _queueFamilyIndices;

	/// <summary>Vulkan objects.</summary>
	std::unique_ptr<DeviceResources> _deviceResources;

	/// <summary>Initial value for the bounds in the x dimension for the square volume where the particle simulation is being performed.</summary>
	float _initialBoundingX;

	/// <summary>Bounds in the x dimension for the volume where the particle simulation is being performed.</summary>
	float _lowerBoundX;

	/// <summary>Bounds in the x dimension for the volume where the particle simulation is being performed.</summary>
	float _upperBoundX;

	/// <summary>Bounds in the y dimension for the volume where the particle simulation is being performed.</summary>
	float _lowerBoundY;

	/// <summary>Bounds in the y dimension for the volume where the particle simulation is being performed.</summary>
	float _upperBoundY;

	/// <summary>Bounds in the z dimension for the volume where the particle simulation is being performed.</summary>
	float _lowerBoundZ;

	/// <summary>Bounds in the z dimension for the volume where the particle simulation is being performed.</summary>
	float _upperBoundZ;

	/// <summary>Number of swapchain images when running the sample on a specific device.</summary>
	uint32_t _swapchainLength;

	/// <summary>Flag for the logic of the bounding x animation.</summary>
	bool _boundingXGoingToLowerValue;

	/// <summary>Helper variable for the logic of the bounding x animation.</summary>
	float _boundingXAnimationAccumulatedTime;

	/// <summary>Accumulayed time since the first call to updateSettingsBufferViews.</summary>
	float _accumulatedExecutionTime;

	/// <summary>Lower corner of the uniform acceleration grid in world space.</summary>
	glm::vec3 _gridMin;

	/// <summary>Number of cells of the uniform acceleration grid in each dimension.</summary>
	glm::ivec3 _gridDim;

	/// <summary>Size of each uniform acceleration grid cell (equal to the particle core radius).</summary>
	float _cellSize;

	/// <summary>Total number of cells in the uniform acceleration grid.</summary>
	uint32_t _numberCells;
	
public:
	virtual pvr::Result initApplication();
	virtual pvr::Result initView();
	virtual pvr::Result releaseView();
	virtual pvr::Result quitApplication();
	virtual pvr::Result renderFrame();

	void buildDescriptorPool();
	void buildComputeDescriptorSetLayout();
	void buildSphereParticleDescriptorSetLayout();
	void buildComputePipelines();
	void buildParticleBuffer(pvrvk::CommandBuffer commandBuffer);
	void buildGridBuffers();
	void buildParticleSimulationSettingsBuffer();
	void buildParticleDrawingBuffer();
	void updateComputeDescriptorSet();
	void updateGraphicsDescriptorSet();
	void buildSphereVertexIndexBuffer(pvrvk::CommandBuffer commandBuffer);
	void buildSphereDrawingPipeline();
	void buildGraphicsPipelineLayout();
	void recordGraphicsCommandBuffer();
	void recordComputeCommandBuffer();
	void recordDrawMeshCommandBuffer(pvrvk::CommandBuffer commandBuffer, uint32_t frameSlot);
	void animateSimulationBoundingX(float deltaTime);
	void updateSettingsBufferViews(uint32_t frameSlot);
	void buildRenderSnapshotBuffers();
	pvrvk::BufferCreateInfo sharedBufferCreateInfo(VkDeviceSize size, pvrvk::BufferUsageFlags usage) const;
};

/// <summary>Build the descriptor pool used to allocate descriptor sets.</summary>
void VulkanSPHFluidSimulation::buildDescriptorPool()
{
	pvrvk::DescriptorPoolCreateInfo descPoolCreateInfo;
	descPoolCreateInfo.addDescriptorInfo(pvrvk::DescriptorType::e_UNIFORM_BUFFER_DYNAMIC, static_cast<uint16_t>(_framesInFlight));
	descPoolCreateInfo.addDescriptorInfo(pvrvk::DescriptorType::e_UNIFORM_BUFFER, static_cast<uint16_t>(_framesInFlight));
	descPoolCreateInfo.addDescriptorInfo(pvrvk::DescriptorType::e_STORAGE_BUFFER, static_cast<uint16_t>(_framesInFlight * 7));
	descPoolCreateInfo.setMaxDescriptorSets(static_cast<uint16_t>(_framesInFlight * 2));
	_deviceResources->descriptorPool = _deviceResources->device->createDescriptorPool(descPoolCreateInfo);
	_deviceResources->descriptorPool->setObjectName("DescriptorPool");
}

/// <summary>Build the descriptor set layout used in the compute pipeline and pipeline for the particle simulation.</summary>
void VulkanSPHFluidSimulation::buildComputeDescriptorSetLayout()
{
	pvrvk::DescriptorSetLayoutCreateInfo layoutCreateInfo;

	layoutCreateInfo.setBinding(0, pvrvk::DescriptorType::e_UNIFORM_BUFFER_DYNAMIC, 1, pvrvk::ShaderStageFlags::e_COMPUTE_BIT); // Binding 0 will have computeSimulationSettingsBuffer buffer
	layoutCreateInfo.setBinding(1, pvrvk::DescriptorType::e_STORAGE_BUFFER, 1, pvrvk::ShaderStageFlags::e_COMPUTE_BIT); // Binding 1 will have particleBuffer buffer
	layoutCreateInfo.setBinding(2, pvrvk::DescriptorType::e_STORAGE_BUFFER, 1, pvrvk::ShaderStageFlags::e_COMPUTE_BIT); // Binding 2 will have cellCountBuffer buffer
	layoutCreateInfo.setBinding(3, pvrvk::DescriptorType::e_STORAGE_BUFFER, 1, pvrvk::ShaderStageFlags::e_COMPUTE_BIT); // Binding 3 will have cellStartBuffer buffer
	layoutCreateInfo.setBinding(4, pvrvk::DescriptorType::e_STORAGE_BUFFER, 1, pvrvk::ShaderStageFlags::e_COMPUTE_BIT); // Binding 4 will have cellOffsetBuffer buffer
	layoutCreateInfo.setBinding(5, pvrvk::DescriptorType::e_STORAGE_BUFFER, 1, pvrvk::ShaderStageFlags::e_COMPUTE_BIT); // Binding 5 will have sortedIndicesBuffer buffer
	layoutCreateInfo.setBinding(6, pvrvk::DescriptorType::e_STORAGE_BUFFER, 1, pvrvk::ShaderStageFlags::e_COMPUTE_BIT);
	layoutCreateInfo.setBinding(7, pvrvk::DescriptorType::e_STORAGE_BUFFER, 1, pvrvk::ShaderStageFlags::e_COMPUTE_BIT); // Binding 7 will have particleCellBuffer buffer
	_deviceResources->computeDescriptorSetLayout = _deviceResources->device->createDescriptorSetLayout(layoutCreateInfo);
}

/// <summary>Build the descriptor set layout used in the graphics pipeline to draw the particles.</summary>
void VulkanSPHFluidSimulation::buildSphereParticleDescriptorSetLayout()
{
	pvrvk::DescriptorSetLayoutCreateInfo layoutCreateInfo;

	layoutCreateInfo.setBinding(0, pvrvk::DescriptorType::e_UNIFORM_BUFFER, 1, pvrvk::ShaderStageFlags::e_VERTEX_BIT); // Binding 0 will have sceneSettingsBuffer buffer
	_deviceResources->graphicsDescriptorSetLayout = _deviceResources->device->createDescriptorSetLayout(layoutCreateInfo);
}

/// <summary>Build the three compute pipelines needed for the particle simulation, which share the same pipeline layout.</summary>
void VulkanSPHFluidSimulation::buildComputePipelines()
{
	{
		pvrvk::PipelineLayoutCreateInfo createInfo;
		createInfo.addDescSetLayout(_deviceResources->computeDescriptorSetLayout);
		_deviceResources->computePipelinelayout = _deviceResources->device->createPipelineLayout(createInfo);
	}

	{
		pvrvk::ShaderModule computeShaderDensityPressureUpdate =
			_deviceResources->device->createShaderModule(pvrvk::ShaderModuleCreateInfo(getAssetStream(ComputeDensityPressureUpdate)->readToEnd<uint32_t>()));

		pvrvk::ComputePipelineCreateInfo createInfo;
		createInfo.computeShader.setShader(computeShaderDensityPressureUpdate);
		createInfo.pipelineLayout = _deviceResources->computePipelinelayout;
		_deviceResources->computePipelineDensityPressureUpdate = _deviceResources->device->createComputePipeline(createInfo, _deviceResources->pipelineCache);		
		_deviceResources->computePipelineDensityPressureUpdate->setObjectName("DensityPressureUpdateComputePipeline");
	}

	{
		pvrvk::ShaderModule computeAccelerationUpdate =
			_deviceResources->device->createShaderModule(pvrvk::ShaderModuleCreateInfo(getAssetStream(AccelerationUpdate)->readToEnd<uint32_t>()));

		pvrvk::ComputePipelineCreateInfo createInfo;
		createInfo.computeShader.setShader(computeAccelerationUpdate);
		createInfo.pipelineLayout = _deviceResources->computePipelinelayout;
		_deviceResources->computePipelineAccelerationUpdate = _deviceResources->device->createComputePipeline(createInfo, _deviceResources->pipelineCache);
		_deviceResources->computePipelineAccelerationUpdate->setObjectName("AccelerationUpdateComputePipeline");
	}

	{
		pvrvk::ShaderModule computePositionUpdate = _deviceResources->device->createShaderModule(pvrvk::ShaderModuleCreateInfo(getAssetStream(PositionUpdate)->readToEnd<uint32_t>()));

		pvrvk::ComputePipelineCreateInfo createInfo;
		createInfo.computeShader.setShader(computePositionUpdate);
		createInfo.pipelineLayout = _deviceResources->computePipelinelayout;
		_deviceResources->computePipelinePositionUpdate = _deviceResources->device->createComputePipeline(createInfo, _deviceResources->pipelineCache);
		_deviceResources->computePipelinePositionUpdate->setObjectName("PositionUpdateComputePipeline");
	}

	{
		pvrvk::ShaderModule computeCountCells = _deviceResources->device->createShaderModule(pvrvk::ShaderModuleCreateInfo(getAssetStream(CountCells)->readToEnd<uint32_t>()));

		pvrvk::ComputePipelineCreateInfo createInfo;
		createInfo.computeShader.setShader(computeCountCells);
		createInfo.pipelineLayout = _deviceResources->computePipelinelayout;
		_deviceResources->computePipelineCountCells = _deviceResources->device->createComputePipeline(createInfo, _deviceResources->pipelineCache);
		_deviceResources->computePipelineCountCells->setObjectName("CountCellsComputePipeline");
	}

	{
		pvrvk::ShaderModule computePrefixSum = _deviceResources->device->createShaderModule(pvrvk::ShaderModuleCreateInfo(getAssetStream(PrefixSum)->readToEnd<uint32_t>()));

		pvrvk::ComputePipelineCreateInfo createInfo;
		createInfo.computeShader.setShader(computePrefixSum);
		createInfo.pipelineLayout = _deviceResources->computePipelinelayout;
		_deviceResources->computePipelinePrefixSum = _deviceResources->device->createComputePipeline(createInfo, _deviceResources->pipelineCache);
		_deviceResources->computePipelinePrefixSum->setObjectName("PrefixSumComputePipeline");
	}

	{
		pvrvk::ShaderModule computeScatterParticles = _deviceResources->device->createShaderModule(pvrvk::ShaderModuleCreateInfo(getAssetStream(ScatterParticles)->readToEnd<uint32_t>()));

		pvrvk::ComputePipelineCreateInfo createInfo;
		createInfo.computeShader.setShader(computeScatterParticles);
		createInfo.pipelineLayout = _deviceResources->computePipelinelayout;
		_deviceResources->computePipelineScatterParticles = _deviceResources->device->createComputePipeline(createInfo, _deviceResources->pipelineCache);
		_deviceResources->computePipelineScatterParticles->setObjectName("ScatterParticlesComputePipeline");
	}
}

/// <summary>Build a storage buffer which will contain all the particle information and initialise it.</summary>
/// <param name="commandBuffer">command buffer to record commands required to build the buffer</param>
void VulkanSPHFluidSimulation::buildParticleBuffer(pvrvk::CommandBuffer commandBuffer)
{
	_deviceResources->particleBuffer = pvr::utils::createBuffer(_deviceResources->device,
		sharedBufferCreateInfo(static_cast<VkDeviceSize>(particleSystemBufferSize),
			pvrvk::BufferUsageFlags::e_STORAGE_BUFFER_BIT | pvrvk::BufferUsageFlags::e_TRANSFER_DST_BIT | pvrvk::BufferUsageFlags::e_TRANSFER_SRC_BIT),
		pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT, pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT, nullptr, pvr::utils::vma::AllocationCreateFlags::e_NONE);
	_deviceResources->particleBuffer->setObjectName("ParticleSBO");

	std::vector<Particle> vectorParticleInitial(numberParticles);
	int halfNumberParticlesPerDimensionX = numberParticlesPerDimensionX / 2;
	int halfNumberParticlesPerDimensionY = numberParticlesPerDimensionY / 2;
	int halfNumberParticlesPerDimensionZ = numberParticlesPerDimensionZ / 2;
	float particleOffset = 4.0f * (2.0f * particleSimulationRadius);
	uint32_t counter = 0;

	float minX =  1.0f * float(numberParticlesPerDimensionX) * particleOffset;
	float minY =  1.0f * float(numberParticlesPerDimensionX) * particleOffset;
	float minZ =  1.0f * float(numberParticlesPerDimensionY) * particleOffset;
	float maxX = -1.0f * float(numberParticlesPerDimensionY) * particleOffset;
	float maxY = -1.0f * float(numberParticlesPerDimensionZ) * particleOffset;
	float maxZ = -1.0f * float(numberParticlesPerDimensionZ) * particleOffset;

	for (int i = -halfNumberParticlesPerDimensionX; i < halfNumberParticlesPerDimensionX; ++i)
	{
		for (int j = -halfNumberParticlesPerDimensionY; j < halfNumberParticlesPerDimensionY; ++j)
		{
			for (int k = -halfNumberParticlesPerDimensionZ; k < halfNumberParticlesPerDimensionZ; ++k)
			{
				glm::vec4 position = glm::vec4(particleOffset * i + particleOffset * 0.5f, particleOffset * j + particleOffset * 0.5f, particleOffset * k + particleOffset * 0.5f, 1.0f);
				vectorParticleInitial[counter].positionDensity = position;
				vectorParticleInitial[counter].velocityPressure = glm::vec4(0.0f);
				counter++;

				minX = glm::min(minX, position.x);
				minY = glm::min(minY, position.y);
				minZ = glm::min(minZ, position.z);

				maxX = glm::max(maxX, position.x);
				maxY = glm::max(maxY, position.y);
				maxZ = glm::max(maxZ, position.z);
			}
		}
	}

	_lowerBoundX = minX;
	_upperBoundX = maxX;
	_lowerBoundY = -5.0f;
	_upperBoundY = maxY;
	_lowerBoundZ = minZ;
	_upperBoundZ = maxZ;
	_initialBoundingX = _upperBoundX;

	pvr::utils::updateBufferUsingStagingBuffer(_deviceResources->device, _deviceResources->particleBuffer, commandBuffer, vectorParticleInitial.data(), 0, particleSystemBufferSize, nullptr);
}

/// <summary>Build the device local buffers backing the uniform acceleration grid (per-cell counts, start offsets, scatter cursors and the
/// particle indices sorted by cell) and compute the grid dimensions from the simulation bounds. The cell size equals the particle core radius
/// so that the per-particle neighbour search only needs to inspect the surrounding 3x3x3 block of cells</summary>
void VulkanSPHFluidSimulation::buildGridBuffers()
{
	_cellSize = particleSimulationCoreRadius;

	// A couple of cells of margin around the simulation bounds, plus extra headroom above the fluid where particles can be pushed upwards
	const float margin = _cellSize * 2.0f;
	const float topHeadroom = 4.0f;

	_gridMin = glm::vec3(_lowerBoundX - margin, _lowerBoundY - margin, _lowerBoundZ - margin);
	const glm::vec3 gridMax = glm::vec3(_upperBoundX + margin, _upperBoundY + margin + topHeadroom, _upperBoundZ + margin);

	_gridDim = glm::max(glm::ivec3(glm::ceil((gridMax - _gridMin) / _cellSize)), glm::ivec3(1));
	_numberCells = static_cast<uint32_t>(_gridDim.x) * static_cast<uint32_t>(_gridDim.y) * static_cast<uint32_t>(_gridDim.z);

	const VkDeviceSize cellBufferSize = static_cast<VkDeviceSize>(_numberCells) * sizeof(uint32_t);
	const VkDeviceSize indexBufferSize = static_cast<VkDeviceSize>(numberParticles) * sizeof(uint32_t);

	_deviceResources->cellCountBuffer = pvr::utils::createBuffer(_deviceResources->device,
		pvrvk::BufferCreateInfo(cellBufferSize, pvrvk::BufferUsageFlags::e_STORAGE_BUFFER_BIT | pvrvk::BufferUsageFlags::e_TRANSFER_DST_BIT), pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT,
		pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT, _deviceResources->vmaAllocator, pvr::utils::vma::AllocationCreateFlags::e_NONE);
	_deviceResources->cellCountBuffer->setObjectName("CellCountSBO");

	_deviceResources->cellStartBuffer = pvr::utils::createBuffer(_deviceResources->device,
		pvrvk::BufferCreateInfo(cellBufferSize, pvrvk::BufferUsageFlags::e_STORAGE_BUFFER_BIT), pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT,
		pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT, _deviceResources->vmaAllocator, pvr::utils::vma::AllocationCreateFlags::e_NONE);
	_deviceResources->cellStartBuffer->setObjectName("CellStartSBO");

	_deviceResources->cellOffsetBuffer = pvr::utils::createBuffer(_deviceResources->device,
		pvrvk::BufferCreateInfo(cellBufferSize, pvrvk::BufferUsageFlags::e_STORAGE_BUFFER_BIT), pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT,
		pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT, _deviceResources->vmaAllocator, pvr::utils::vma::AllocationCreateFlags::e_NONE);
	_deviceResources->cellOffsetBuffer->setObjectName("CellOffsetSBO");

	_deviceResources->sortedIndicesBuffer = pvr::utils::createBuffer(_deviceResources->device,
		pvrvk::BufferCreateInfo(indexBufferSize, pvrvk::BufferUsageFlags::e_STORAGE_BUFFER_BIT), pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT,
		pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT, _deviceResources->vmaAllocator, pvr::utils::vma::AllocationCreateFlags::e_NONE);
	_deviceResources->sortedIndicesBuffer->setObjectName("SortedIndicesSBO");

	_deviceResources->particleCellBuffer = pvr::utils::createBuffer(_deviceResources->device,
		pvrvk::BufferCreateInfo(indexBufferSize, pvrvk::BufferUsageFlags::e_STORAGE_BUFFER_BIT), pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT,
		pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT, _deviceResources->vmaAllocator, pvr::utils::vma::AllocationCreateFlags::e_NONE);
	_deviceResources->particleCellBuffer->setObjectName("ParticleCellSBO");

	_deviceResources->updatedVelocityBuffer = pvr::utils::createBuffer(_deviceResources->device,
		pvrvk::BufferCreateInfo(static_cast<VkDeviceSize>(numberParticles) * sizeof(glm::vec4), pvrvk::BufferUsageFlags::e_STORAGE_BUFFER_BIT),
		pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT, pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT, _deviceResources->vmaAllocator,
		pvr::utils::vma::AllocationCreateFlags::e_NONE);
	_deviceResources->updatedVelocityBuffer->setObjectName("UpdatedVelocitySBO");
}

/// <summary>Build a buffer with the particle simulation settings, together with a structured view of it to change values from the host.</summary>
void VulkanSPHFluidSimulation::buildParticleSimulationSettingsBuffer()
{
	// Uniform buffer with the scene settings
	pvr::utils::StructuredMemoryDescription desc;
	desc.addElement("numberParticles", pvr::GpuDatatypes::Integer);
	desc.addElement("deltaTime", pvr::GpuDatatypes::Float);
	desc.addElement("lowerBoundX", pvr::GpuDatatypes::Float);
	desc.addElement("upperBoundX", pvr::GpuDatatypes::Float);
	desc.addElement("lowerBoundY", pvr::GpuDatatypes::Float);
	desc.addElement("upperBoundY", pvr::GpuDatatypes::Float);
	desc.addElement("lowerBoundZ", pvr::GpuDatatypes::Float);
	desc.addElement("upperBoundZ", pvr::GpuDatatypes::Float);
	desc.addElement("radius", pvr::GpuDatatypes::Float);
	desc.addElement("coreRadius", pvr::GpuDatatypes::Float);
	desc.addElement("mass", pvr::GpuDatatypes::Float);
	desc.addElement("fluidRestDensity", pvr::GpuDatatypes::Float);
	desc.addElement("fluidStiffness", pvr::GpuDatatypes::Float);
	desc.addElement("fluidViscosity", pvr::GpuDatatypes::Float);
	desc.addElement("speedDecay", pvr::GpuDatatypes::Float);
	desc.addElement("cellSize", pvr::GpuDatatypes::Float);
	desc.addElement("gridMinX", pvr::GpuDatatypes::Float);
	desc.addElement("gridMinY", pvr::GpuDatatypes::Float);
	desc.addElement("gridMinZ", pvr::GpuDatatypes::Float);
	desc.addElement("gridDimX", pvr::GpuDatatypes::Integer);
	desc.addElement("gridDimY", pvr::GpuDatatypes::Integer);
	desc.addElement("gridDimZ", pvr::GpuDatatypes::Integer);
	desc.addElement("numberCells", pvr::GpuDatatypes::Integer);
	desc.addElement("gravity", pvr::GpuDatatypes::vec3);
	
	_deviceResources->computeSimulationSettingsBufferView.initDynamic(desc, _framesInFlight, pvr::BufferUsageFlags::UniformBuffer,
		static_cast<uint32_t>(_deviceResources->device->getPhysicalDevice()->getProperties().getLimits().getMinUniformBufferOffsetAlignment()));

	_deviceResources->computeSimulationSettingsBuffer = pvr::utils::createBuffer(_deviceResources->device,
		pvrvk::BufferCreateInfo(_deviceResources->computeSimulationSettingsBufferView.getSize(), pvrvk::BufferUsageFlags::e_UNIFORM_BUFFER_BIT),
		pvrvk::MemoryPropertyFlags::e_HOST_VISIBLE_BIT,
		pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT | pvrvk::MemoryPropertyFlags::e_HOST_VISIBLE_BIT | pvrvk::MemoryPropertyFlags::e_HOST_COHERENT_BIT,
		_deviceResources->vmaAllocator,
		pvr::utils::vma::AllocationCreateFlags::e_MAPPED_BIT);
	_deviceResources->computeSimulationSettingsBuffer->setObjectName("ComputeSimulationSettingsUBO");

	_deviceResources->computeSimulationSettingsBufferView.pointToMappedMemory(_deviceResources->computeSimulationSettingsBuffer->getDeviceMemory()->getMappedData());

	// Update those values which remain constant during the particle simulation
	for (uint32_t i = 0; i < _framesInFlight; ++i)
	{
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("numberParticles", 0, i).setValue(numberParticles);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("lowerBoundX", 0, i).setValue(_lowerBoundX);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("upperBoundX", 0, i).setValue(_upperBoundX);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("lowerBoundY", 0, i).setValue(_lowerBoundY);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("upperBoundY", 0, i).setValue(_upperBoundY);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("lowerBoundZ", 0, i).setValue(_lowerBoundZ);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("upperBoundZ", 0, i).setValue(_upperBoundZ);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("radius", 0, i).setValue(particleSimulationRadius);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("coreRadius", 0, i).setValue(particleSimulationCoreRadius);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("mass", 0, i).setValue(particleSimulationMass);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("fluidRestDensity", 0, i).setValue(particleSimulationFluidRestDensity);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("fluidStiffness", 0, i).setValue(particleSimulationFluidStiffness);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("fluidViscosity", 0, i).setValue(particleSimulationFluidViscosity);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("speedDecay", 0, i).setValue(particleSimulationSpeedDecay);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("cellSize", 0, i).setValue(_cellSize);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("gridMinX", 0, i).setValue(_gridMin.x);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("gridMinY", 0, i).setValue(_gridMin.y);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("gridMinZ", 0, i).setValue(_gridMin.z);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("gridDimX", 0, i).setValue(_gridDim.x);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("gridDimY", 0, i).setValue(_gridDim.y);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("gridDimZ", 0, i).setValue(_gridDim.z);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("numberCells", 0, i).setValue(static_cast<int>(_numberCells));
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("gravity", 0, i).setValue(particleSimulationGravity);

		// if the memory property flags used by the buffers' device memory do not contain e_HOST_COHERENT_BIT then we must flush the memory
		if (static_cast<uint32_t>(_deviceResources->computeSimulationSettingsBuffer->getDeviceMemory()->getMemoryFlags() & pvrvk::MemoryPropertyFlags::e_HOST_COHERENT_BIT) == 0)
		{
			_deviceResources->computeSimulationSettingsBuffer->getDeviceMemory()->flushRange(_deviceResources->computeSimulationSettingsBufferView.getDynamicSliceOffset(i),
				_deviceResources->computeSimulationSettingsBufferView.getDynamicSliceSize());
		}
	}
}

/// <summary>Build a buffer with the particle drawing settings, together with a structured view of it to change values from the host.</summary>
void VulkanSPHFluidSimulation::buildParticleDrawingBuffer()
{
	pvr::utils::StructuredMemoryDescription desc;
	desc.addElement("viewProjectionMatrix", pvr::GpuDatatypes::mat4x4);
	desc.addElement("modelMatrix", pvr::GpuDatatypes::mat4x4);

	_deviceResources->sceneSettingsBufferView.initDynamic(desc, _framesInFlight, pvr::BufferUsageFlags::UniformBuffer,
		static_cast<uint32_t>(_deviceResources->device->getPhysicalDevice()->getProperties().getLimits().getMinUniformBufferOffsetAlignment()));

	_deviceResources->sceneSettingsBuffer = pvr::utils::createBuffer(_deviceResources->device,
		pvrvk::BufferCreateInfo(_deviceResources->sceneSettingsBufferView.getSize(), pvrvk::BufferUsageFlags::e_UNIFORM_BUFFER_BIT),
		pvrvk::MemoryPropertyFlags::e_HOST_VISIBLE_BIT,
		pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT | pvrvk::MemoryPropertyFlags::e_HOST_VISIBLE_BIT | pvrvk::MemoryPropertyFlags::e_HOST_COHERENT_BIT,
		_deviceResources->vmaAllocator, pvr::utils::vma::AllocationCreateFlags::e_MAPPED_BIT);
	_deviceResources->sceneSettingsBuffer->setObjectName("SceneSettingsUBO");

	_deviceResources->sceneSettingsBufferView.pointToMappedMemory(_deviceResources->sceneSettingsBuffer->getDeviceMemory()->getMappedData());

	// Update the buffer with those values which stay constant
	glm::mat4 modelMatrix = glm::scale(glm::vec3(0.175f));

	for (uint32_t i = 0; i < _framesInFlight; ++i)
	{
		_deviceResources->sceneSettingsBufferView.getElementByName("modelMatrix", 0, i).setValue(modelMatrix);

		// if the memory property flags used by the buffers' device memory does not contain e_HOST_COHERENT_BIT then we must flush the memory
		if (static_cast<uint32_t>(_deviceResources->sceneSettingsBuffer->getDeviceMemory()->getMemoryFlags() & pvrvk::MemoryPropertyFlags::e_HOST_COHERENT_BIT) == 0)
		{
			_deviceResources->sceneSettingsBuffer->getDeviceMemory()->flushRange(
				_deviceResources->sceneSettingsBufferView.getDynamicSliceOffset(i), _deviceResources->sceneSettingsBufferView.getDynamicSliceSize());
		}
	}
}

/// <summary>Update the compute descriptor sets (one per frame slot). The same descriptor set is used for every compute dispatch of the particle simulation</summary>
void VulkanSPHFluidSimulation::updateComputeDescriptorSet()
{
	std::vector<pvrvk::WriteDescriptorSet> writeDescSets;

	_deviceResources->vectorComputeDescriptorSet.resize(_framesInFlight);

	for (uint32_t i = 0; i < _framesInFlight; ++i)
	{
		_deviceResources->vectorComputeDescriptorSet[i] = _deviceResources->descriptorPool->allocateDescriptorSet(_deviceResources->computeDescriptorSetLayout);
		_deviceResources->vectorComputeDescriptorSet[i]->setObjectName("ComputeFrameSlot" + std::to_string(i) + "DescriptorSet");

		// Binding 0: computeSimulationSettingsBuffer
		pvrvk::DescriptorBufferInfo descriptorBufferInfoUniform = pvrvk::DescriptorBufferInfo(_deviceResources->computeSimulationSettingsBuffer, 0, _deviceResources->computeSimulationSettingsBufferView.getDynamicSliceSize());
		pvrvk::WriteDescriptorSet writeDescriptorSetUniform = pvrvk::WriteDescriptorSet(pvrvk::DescriptorType::e_UNIFORM_BUFFER_DYNAMIC, _deviceResources->vectorComputeDescriptorSet[i], 0);
		writeDescriptorSetUniform.setBufferInfo(0, descriptorBufferInfoUniform);

		// Binding 1: particleBuffer
		pvrvk::DescriptorBufferInfo descriptorBufferInfoStorage = pvrvk::DescriptorBufferInfo(_deviceResources->particleBuffer, 0, particleSystemBufferSize);
		pvrvk::WriteDescriptorSet writeDescriptorSetStorage = pvrvk::WriteDescriptorSet(pvrvk::DescriptorType::e_STORAGE_BUFFER, _deviceResources->vectorComputeDescriptorSet[i], 1);
		writeDescriptorSetStorage.setBufferInfo(0, descriptorBufferInfoStorage);

		// Binding 2: cellCountBuffer
		pvrvk::WriteDescriptorSet writeDescriptorSetCellCount = pvrvk::WriteDescriptorSet(pvrvk::DescriptorType::e_STORAGE_BUFFER, _deviceResources->vectorComputeDescriptorSet[i], 2);
		writeDescriptorSetCellCount.setBufferInfo(0, pvrvk::DescriptorBufferInfo(_deviceResources->cellCountBuffer, 0, _deviceResources->cellCountBuffer->getSize()));

		// Binding 3: cellStartBuffer
		pvrvk::WriteDescriptorSet writeDescriptorSetCellStart = pvrvk::WriteDescriptorSet(pvrvk::DescriptorType::e_STORAGE_BUFFER, _deviceResources->vectorComputeDescriptorSet[i], 3);
		writeDescriptorSetCellStart.setBufferInfo(0, pvrvk::DescriptorBufferInfo(_deviceResources->cellStartBuffer, 0, _deviceResources->cellStartBuffer->getSize()));

		// Binding 4: cellOffsetBuffer
		pvrvk::WriteDescriptorSet writeDescriptorSetCellOffset = pvrvk::WriteDescriptorSet(pvrvk::DescriptorType::e_STORAGE_BUFFER, _deviceResources->vectorComputeDescriptorSet[i], 4);
		writeDescriptorSetCellOffset.setBufferInfo(0, pvrvk::DescriptorBufferInfo(_deviceResources->cellOffsetBuffer, 0, _deviceResources->cellOffsetBuffer->getSize()));

		// Binding 5: sortedIndicesBuffer
		pvrvk::WriteDescriptorSet writeDescriptorSetSortedIndices = pvrvk::WriteDescriptorSet(pvrvk::DescriptorType::e_STORAGE_BUFFER, _deviceResources->vectorComputeDescriptorSet[i], 5);
		writeDescriptorSetSortedIndices.setBufferInfo(0, pvrvk::DescriptorBufferInfo(_deviceResources->sortedIndicesBuffer, 0, _deviceResources->sortedIndicesBuffer->getSize()));

		pvrvk::WriteDescriptorSet writeDescriptorSetUpdatedVelocity = pvrvk::WriteDescriptorSet(pvrvk::DescriptorType::e_STORAGE_BUFFER, _deviceResources->vectorComputeDescriptorSet[i], 6);
		writeDescriptorSetUpdatedVelocity.setBufferInfo(0, pvrvk::DescriptorBufferInfo(_deviceResources->updatedVelocityBuffer, 0, _deviceResources->updatedVelocityBuffer->getSize()));

		// Binding 7: particleCellBuffer
		pvrvk::WriteDescriptorSet writeDescriptorSetParticleCell = pvrvk::WriteDescriptorSet(pvrvk::DescriptorType::e_STORAGE_BUFFER, _deviceResources->vectorComputeDescriptorSet[i], 7);
		writeDescriptorSetParticleCell.setBufferInfo(0, pvrvk::DescriptorBufferInfo(_deviceResources->particleCellBuffer, 0, _deviceResources->particleCellBuffer->getSize()));

		writeDescSets.push_back(writeDescriptorSetUniform);
		writeDescSets.push_back(writeDescriptorSetStorage);
		writeDescSets.push_back(writeDescriptorSetCellCount);
		writeDescSets.push_back(writeDescriptorSetCellStart);
		writeDescSets.push_back(writeDescriptorSetCellOffset);
		writeDescSets.push_back(writeDescriptorSetSortedIndices);
		writeDescSets.push_back(writeDescriptorSetUpdatedVelocity);
		writeDescSets.push_back(writeDescriptorSetParticleCell);
	}

	_deviceResources->device->updateDescriptorSets(writeDescSets.data(), static_cast<uint32_t>(writeDescSets.size()), nullptr, 0);
}

/// <summary>Update the graphics descriptor sets (one per frame slot), each pointing at that slot's scene settings slice</summary>
void VulkanSPHFluidSimulation::updateGraphicsDescriptorSet()
{
	std::vector<pvrvk::WriteDescriptorSet> writeDescSets;

	_deviceResources->vectorGraphicsDescriptorSet.resize(_framesInFlight);

	for (uint32_t i = 0; i < _framesInFlight; ++i)
	{
		_deviceResources->vectorGraphicsDescriptorSet[i] = _deviceResources->descriptorPool->allocateDescriptorSet(_deviceResources->graphicsDescriptorSetLayout);
		_deviceResources->vectorGraphicsDescriptorSet[i]->setObjectName("GraphicsFrameSlot" + std::to_string(i) + "DescriptorSet");

		// Binding 0: sceneSettingsBuffer
		pvrvk::DescriptorBufferInfo descriptorBufferInfoUniform = pvrvk::DescriptorBufferInfo(_deviceResources->sceneSettingsBuffer,
			_deviceResources->sceneSettingsBufferView.getDynamicSliceOffset(i), _deviceResources->sceneSettingsBufferView.getDynamicSliceSize());
		pvrvk::WriteDescriptorSet writeDescriptorSetUniform = pvrvk::WriteDescriptorSet(pvrvk::DescriptorType::e_UNIFORM_BUFFER, _deviceResources->vectorGraphicsDescriptorSet[i], 0);
		writeDescriptorSetUniform.setBufferInfo(0, descriptorBufferInfoUniform);

		writeDescSets.push_back(writeDescriptorSetUniform);
	}

	_deviceResources->device->updateDescriptorSets(writeDescSets.data(), static_cast<uint32_t>(writeDescSets.size()), nullptr, 0);
}

/// <summary>Create info for buffers accessed from both the graphics and compute queues: concurrent sharing only when the two queue families differ</summary>
pvrvk::BufferCreateInfo VulkanSPHFluidSimulation::sharedBufferCreateInfo(VkDeviceSize size, pvrvk::BufferUsageFlags usage) const
{
	if (_queueFamilyIndices[0] == _queueFamilyIndices[1]) { return pvrvk::BufferCreateInfo(size, usage); }
	return pvrvk::BufferCreateInfo(size, usage, pvrvk::BufferCreateFlags::e_NONE, pvrvk::SharingMode::e_CONCURRENT, _queueFamilyIndices.data(),
		static_cast<uint32_t>(_queueFamilyIndices.size()));
}

/// <summary>Build one render snapshot buffer per frame slot. Compute copies the particle buffer into its slot's snapshot, which graphics then reads as the
/// instance buffer, so the next frame's simulation can overwrite the particle buffer while this frame is still being drawn</summary>
void VulkanSPHFluidSimulation::buildRenderSnapshotBuffers()
{
	_deviceResources->renderSnapshotBuffers.resize(_framesInFlight);
	for (uint32_t i = 0; i < _framesInFlight; ++i)
	{
		_deviceResources->renderSnapshotBuffers[i] = pvr::utils::createBuffer(_deviceResources->device,
			sharedBufferCreateInfo(static_cast<VkDeviceSize>(particleSystemBufferSize),
				pvrvk::BufferUsageFlags::e_VERTEX_BUFFER_BIT | pvrvk::BufferUsageFlags::e_TRANSFER_DST_BIT),
			pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT, pvrvk::MemoryPropertyFlags::e_DEVICE_LOCAL_BIT, _deviceResources->vmaAllocator,
			pvr::utils::vma::AllocationCreateFlags::e_NONE);
		_deviceResources->renderSnapshotBuffers[i]->setObjectName("RenderSnapshotFrameSlot" + std::to_string(i));
	}
}

/// <summary>Build the vertex and index buffers for the sphere 3D model used to draw the particles.</summary>
/// <param name="commandBuffer">command buffer to record commands required to build the vertex and index buffers</param>
void VulkanSPHFluidSimulation::buildSphereVertexIndexBuffer(pvrvk::CommandBuffer commandBuffer)
{
	bool requiresCommandBufferSubmission = false;
	pvr::utils::createSingleBuffersFromMesh(_deviceResources->device, _sphereScene->getMesh(0), _deviceResources->sphereVertexBufferObject,
		_deviceResources->sphereIndexBufferObject,
		commandBuffer,
		requiresCommandBufferSubmission, _deviceResources->vmaAllocator);
}

/// <summary>Build the graphics pipeline used to draw the particles in the scene, using instanced rendering.</summary>
void VulkanSPHFluidSimulation::buildSphereDrawingPipeline()
{
	pvrvk::PipelineColorBlendAttachmentState colorAttachmentState;
	pvrvk::GraphicsPipelineCreateInfo pipeInfo;
	colorAttachmentState.setBlendEnable(false);

	pvrvk::PipelineLayoutCreateInfo pipeLayoutInfo;
	pipeLayoutInfo.addDescSetLayout(_deviceResources->graphicsDescriptorSetLayout);
	_deviceResources->graphicsPipelineLayout = _deviceResources->device->createPipelineLayout(pipeLayoutInfo);

	const pvrvk::Rect2D rect(0, 0, _deviceResources->swapchain->getDimension().getWidth(), _deviceResources->swapchain->getDimension().getHeight());
	pipeInfo.viewport.setViewportAndScissor(0,
		pvrvk::Viewport(static_cast<float>(rect.getOffset().getX()), static_cast<float>(rect.getOffset().getY()), static_cast<float>(rect.getExtent().getWidth()),
			static_cast<float>(rect.getExtent().getHeight())),
		rect);
	pipeInfo.rasterizer.setCullMode(pvrvk::CullModeFlags::e_BACK_BIT);
	pipeInfo.colorBlend.setAttachmentState(0, colorAttachmentState);

	pipeInfo.vertexShader.setShader(_deviceResources->device->createShaderModule(pvrvk::ShaderModuleCreateInfo(getAssetStream(VertShaderSphereSrcFile)->readToEnd<uint32_t>())));
	pipeInfo.fragmentShader.setShader(_deviceResources->device->createShaderModule(pvrvk::ShaderModuleCreateInfo(getAssetStream(FragShaderSphereSrcFile)->readToEnd<uint32_t>())));

	const pvr::assets::Mesh& mesh = _sphereScene->getMesh(0);
	pipeInfo.inputAssembler.setPrimitiveTopology(pvr::utils::convertToPVRVk(mesh.getPrimitiveType()));
	pipeInfo.pipelineLayout = _deviceResources->graphicsPipelineLayout;
	pipeInfo.renderPass = _deviceResources->onScreenFramebuffer[0]->getRenderPass();
	pipeInfo.subpass = 0;

	// shader attributes
	const pvr::utils::VertexBindings sphereVertexAttribBindings[] =
	{
		{ "POSITION", 0 },
		{ "NORMAL", 1 },
	};

	// Enable z-buffer test. We are using a projection matrix optimized for a floating point depth buffer,
	// so the depth test and clear value need to be inverted (1 becomes near, 0 becomes far).
	pipeInfo.depthStencil.enableDepthTest(true);
	pipeInfo.depthStencil.setDepthCompareFunc(pvrvk::CompareOp::e_LESS);
	pipeInfo.depthStencil.enableDepthWrite(true);
	pvr::utils::populateInputAssemblyFromMesh(
		mesh, sphereVertexAttribBindings, sizeof(sphereVertexAttribBindings) / sizeof(sphereVertexAttribBindings[0]),
		pipeInfo.vertexInput, pipeInfo.inputAssembler);

	// For instance rendering two input bindings are defined. The first corresponds to the vertex attrributes from the mesh to be drawn,
	// a sphere, while the second corresponds to the per-instance information buffer, which is the Particle::currPos field of the Particle
	// struct from the particleBuffer buffer where the particle simulation is being performed (this explains the stride value, as there are
	// other fields in the Particle struct which are ignored)
	pvrvk::PipelineVertexInputStateCreateInfo vertexInput; //!< Vertex Input creation info
	pvrvk::VertexInputBindingDescription vertexInputBindingDescription;
	vertexInputBindingDescription.setBinding(0);
	vertexInputBindingDescription.setStride(24); // Stride corresponds to the vertex and normal per-vertex information, with a total of 6 floats
	vertexInputBindingDescription.setInputRate(pvrvk::VertexInputRate::e_VERTEX);

	pvrvk::VertexInputBindingDescription instanceInputBindingDescription;
	instanceInputBindingDescription.setBinding(1);
	instanceInputBindingDescription.setStride(sizeof(Particle)); // Stride corresponds to the size of the Particle struct
	instanceInputBindingDescription.setInputRate(pvrvk::VertexInputRate::e_INSTANCE);

	vertexInput.addInputBinding(vertexInputBindingDescription);
	vertexInput.addInputBinding(instanceInputBindingDescription);

	// Input attributes at index 0 are vertex and normal, each requiring three floats
	vertexInput.addInputAttribute(pvrvk::VertexInputAttributeDescription(0, vertexBufferBindID, pvrvk::Format::e_R32G32B32_SFLOAT, 0));
	vertexInput.addInputAttribute(pvrvk::VertexInputAttributeDescription(1, vertexBufferBindID, pvrvk::Format::e_R32G32B32_SFLOAT, 12));

	// Input attributes at index 1 is a position, requiring three floats
	vertexInput.addInputAttribute(pvrvk::VertexInputAttributeDescription(2, instanceBufferBindID, pvrvk::Format::e_R32G32B32A32_SFLOAT, 0));

	pipeInfo.vertexInput = vertexInput;
	pipeInfo.inputAssembler = pvrvk::PipelineInputAssemblerStateCreateInfo(); // Default parameters from the constructor

	_deviceResources->sphereDrawingPipeline = _deviceResources->device->createGraphicsPipeline(pipeInfo, _deviceResources->pipelineCache);
	_deviceResources->sphereDrawingPipeline->setObjectName("SphereMeshGraphicsPipeline");
}

/// <summary>Record for each element in DeviceResources::computeCommandBuffers (one per frame slot) the command buffers corresponding
/// to the compute commands used to perform the particle simulation. A barrier is added between commands to guarantee the updates from previous compute dispatches
/// will be visible for the new dispatch. Each command buffer ends by copying the particle buffer into that slot's render snapshot</summary>
void VulkanSPHFluidSimulation::recordComputeCommandBuffer()
{
	// When using the VK_KHR_synchronization2 extension for memory barriers, the usual fields are present at the VkBufferMemoryBarrier memory barrier struct (source and
	// destination access mask, source and destination queue familiy index), but VkBufferMemoryBarrier2KHR also incorporates source and destination pipeline stage, which is
	// individually specified per buffer memory barrier struct (VkBufferMemoryBarrier2KHR), and per image memory barrier struct (VkImageMemoryBarrier2KHR)

	// A single barrier set covering every storage buffer touched by the simulation. It is placed between each compute dispatch so the writes of one
	// pass (including atomics) are visible to the reads and writes of the next pass inside the same command buffer
	const pvrvk::Buffer gridBuffers[] = { _deviceResources->particleBuffer, _deviceResources->cellCountBuffer, _deviceResources->cellStartBuffer,
		_deviceResources->cellOffsetBuffer, _deviceResources->sortedIndicesBuffer, _deviceResources->updatedVelocityBuffer, _deviceResources->particleCellBuffer };

	pvrvk::MemoryBarrierSet2 barrier2;
	for (const pvrvk::Buffer& buffer : gridBuffers)
	{
		barrier2.addBarrier(pvrvk::BufferMemoryBarrier2(pvrvk::PipelineStageFlagBits2KHR::e_2_COMPUTE_SHADER_BIT_KHR, // srcStageMask
			pvrvk::PipelineStageFlagBits2KHR::e_2_COMPUTE_SHADER_BIT_KHR, // dstStageMask
			pvrvk::AccessFlagBits2KHR::e_2_SHADER_WRITE_BIT_KHR | pvrvk::AccessFlagBits2KHR::e_2_SHADER_READ_BIT_KHR, // srcAccessMask
			pvrvk::AccessFlagBits2KHR::e_2_SHADER_WRITE_BIT_KHR | pvrvk::AccessFlagBits2KHR::e_2_SHADER_READ_BIT_KHR, // dstAccessMask
			_deviceResources->computeQueue->getFamilyIndex(), // srcQueueFamilyIndexParam
			_deviceResources->computeQueue->getFamilyIndex(), // dstQueueFamilyIndexParam
			buffer, // buffer
			0, // buffer offset
			static_cast<uint32_t>(buffer->getSize()))); // buffer size to apply the barrier to
	}

	const uint32_t numParticleGroups = (numberParticles + computeWorkgroupSize - 1) / computeWorkgroupSize;

	uint32_t offset = 0;

	// Initialize cell counts and stored particle cells once; subsequent frames maintain them incrementally
	pvrvk::CommandBuffer initializeGrid = _deviceResources->computeCommandPool->allocateCommandBuffer();
	initializeGrid->setVKSynchronization2IsSupported(true);
	initializeGrid->begin(pvrvk::CommandBufferUsageFlags::e_ONE_TIME_SUBMIT_BIT);

	initializeGrid->fillBuffer(_deviceResources->cellCountBuffer, 0, 0);

	// Make the zeroed counts visible to the counting shader's atomic reads and writes
	pvrvk::MemoryBarrierSet2 clearToCount;
	clearToCount.addBarrier(pvrvk::BufferMemoryBarrier2(pvrvk::PipelineStageFlagBits2KHR::e_2_CLEAR_BIT_KHR,
		pvrvk::PipelineStageFlagBits2KHR::e_2_COMPUTE_SHADER_BIT_KHR, pvrvk::AccessFlagBits2KHR::e_2_TRANSFER_WRITE_BIT_KHR,
		pvrvk::AccessFlagBits2KHR::e_2_SHADER_READ_BIT_KHR | pvrvk::AccessFlagBits2KHR::e_2_SHADER_WRITE_BIT_KHR,
		VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, _deviceResources->cellCountBuffer, 0, static_cast<uint32_t>(_deviceResources->cellCountBuffer->getSize())));
	initializeGrid->pipelineBarrier2(clearToCount);

	offset = _deviceResources->computeSimulationSettingsBufferView.getDynamicSliceOffset(0);
	initializeGrid->bindDescriptorSets(pvrvk::PipelineBindPoint::e_COMPUTE, _deviceResources->computePipelinelayout, 0,
		&_deviceResources->vectorComputeDescriptorSet[0], 1, &offset, 1);

	initializeGrid->bindPipeline(_deviceResources->computePipelineCountCells);
	initializeGrid->dispatch(numParticleGroups, 1, 1);
	initializeGrid->pipelineBarrier2(barrier2);
	initializeGrid->end();

	// Publish particle uploads from the graphics queue before initialization reads them on the compute queue
	pvrvk::Semaphore uploadReady = _deviceResources->device->createSemaphore();
	pvrvk::SubmitInfo uploadReadySubmit;
	uploadReadySubmit.signalSemaphores = &uploadReady;
	uploadReadySubmit.numSignalSemaphores = 1;
	_deviceResources->graphicsQueue->submit(&uploadReadySubmit, 1);

	// Complete initialization before recording and submitting the recurring simulation work
	pvrvk::PipelineStageFlags initializeWaitStage = pvrvk::PipelineStageFlags::e_COMPUTE_SHADER_BIT;
	pvrvk::SubmitInfo initializeGridSubmit;
	initializeGridSubmit.commandBuffers = &initializeGrid;
	initializeGridSubmit.numCommandBuffers = 1;
	initializeGridSubmit.waitSemaphores = &uploadReady;
	initializeGridSubmit.numWaitSemaphores = 1;
	initializeGridSubmit.waitDstStageMask = &initializeWaitStage;
	_deviceResources->computeQueue->submit(&initializeGridSubmit, 1);
	_deviceResources->computeQueue->waitIdle();

	const pvrvk::BufferCopy snapshotCopy(0, 0, particleSystemBufferSize);

	for (uint32_t i = 0; i < _framesInFlight; ++i)
	{
		const pvrvk::Buffer& snapshot = _deviceResources->renderSnapshotBuffers[i];

		// Publish the integrated positions to the copy below
		pvrvk::MemoryBarrierSet2 toSnapshotCopy;
		toSnapshotCopy.addBarrier(pvrvk::BufferMemoryBarrier2(pvrvk::PipelineStageFlagBits2KHR::e_2_COMPUTE_SHADER_BIT_KHR, pvrvk::PipelineStageFlagBits2KHR::e_2_COPY_BIT_KHR,
			pvrvk::AccessFlagBits2KHR::e_2_SHADER_WRITE_BIT_KHR, pvrvk::AccessFlagBits2KHR::e_2_TRANSFER_READ_BIT_KHR, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
			_deviceResources->particleBuffer, 0, particleSystemBufferSize));

		// The next frame's compute must not overwrite the particle buffer before the copy has read it (write-after-read), and the next copy into this
		// snapshot must be ordered after this one (write-after-write)
		pvrvk::MemoryBarrierSet2 afterSnapshotCopy;
		afterSnapshotCopy.addBarrier(pvrvk::BufferMemoryBarrier2(pvrvk::PipelineStageFlagBits2KHR::e_2_COPY_BIT_KHR, pvrvk::PipelineStageFlagBits2KHR::e_2_COMPUTE_SHADER_BIT_KHR,
			pvrvk::AccessFlagBits2KHR::e_2_NONE_KHR, pvrvk::AccessFlagBits2KHR::e_2_SHADER_WRITE_BIT_KHR | pvrvk::AccessFlagBits2KHR::e_2_SHADER_READ_BIT_KHR,
			VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, _deviceResources->particleBuffer, 0, particleSystemBufferSize));
		afterSnapshotCopy.addBarrier(pvrvk::BufferMemoryBarrier2(pvrvk::PipelineStageFlagBits2KHR::e_2_COPY_BIT_KHR, pvrvk::PipelineStageFlagBits2KHR::e_2_COPY_BIT_KHR,
			pvrvk::AccessFlagBits2KHR::e_2_TRANSFER_WRITE_BIT_KHR, pvrvk::AccessFlagBits2KHR::e_2_TRANSFER_WRITE_BIT_KHR, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
			snapshot, 0, particleSystemBufferSize));

		_deviceResources->computeCommandBuffers[i]->begin();
		pvr::utils::beginCommandBufferDebugLabel(_deviceResources->computeCommandBuffers[i], pvrvk::DebugUtilsLabel("Compute Commands"));

		offset = _deviceResources->computeSimulationSettingsBufferView.getDynamicSliceOffset(i);
		_deviceResources->computeCommandBuffers[i]->bindDescriptorSets(
			pvrvk::PipelineBindPoint::e_COMPUTE, _deviceResources->computePipelinelayout, 0, &_deviceResources->vectorComputeDescriptorSet[i], 1, &offset, 1);

		// Exclusive prefix sum of the per-cell counts to get each cell's start offset (single workgroup)
		_deviceResources->computeCommandBuffers[i]->bindPipeline(_deviceResources->computePipelinePrefixSum);
		_deviceResources->computeCommandBuffers[i]->dispatch(1, 1, 1);
		_deviceResources->computeCommandBuffers[i]->pipelineBarrier2(barrier2);

		// Scatter particle indices into their cell slots (counting sort)
		_deviceResources->computeCommandBuffers[i]->bindPipeline(_deviceResources->computePipelineScatterParticles);
		_deviceResources->computeCommandBuffers[i]->dispatch(numParticleGroups, 1, 1);
		_deviceResources->computeCommandBuffers[i]->pipelineBarrier2(barrier2);

		// Density and pressure update, now using the grid for neighbour search
		_deviceResources->computeCommandBuffers[i]->bindPipeline(_deviceResources->computePipelineDensityPressureUpdate);
		_deviceResources->computeCommandBuffers[i]->dispatch(numParticleGroups, 1, 1);
		_deviceResources->computeCommandBuffers[i]->pipelineBarrier2(barrier2);

		// Pressure and viscosity force update, now using the grid for neighbour search
		_deviceResources->computeCommandBuffers[i]->bindPipeline(_deviceResources->computePipelineAccelerationUpdate);
		_deviceResources->computeCommandBuffers[i]->dispatch(numParticleGroups, 1, 1);
		_deviceResources->computeCommandBuffers[i]->pipelineBarrier2(barrier2);

		// Integrate particle positions
		_deviceResources->computeCommandBuffers[i]->bindPipeline(_deviceResources->computePipelinePositionUpdate);
		_deviceResources->computeCommandBuffers[i]->dispatch(numParticleGroups, 1, 1);
		_deviceResources->computeCommandBuffers[i]->pipelineBarrier2(barrier2);

		// Snapshot the particle state for this slot's graphics work
		_deviceResources->computeCommandBuffers[i]->pipelineBarrier2(toSnapshotCopy);
		_deviceResources->computeCommandBuffers[i]->copyBuffer(_deviceResources->particleBuffer, snapshot, 1, &snapshotCopy);
		_deviceResources->computeCommandBuffers[i]->pipelineBarrier2(afterSnapshotCopy);

		pvr::utils::endCommandBufferDebugLabel(_deviceResources->computeCommandBuffers[i]);

		// end recording commands for the current command buffer
		_deviceResources->computeCommandBuffers[i]->end();
	}
}

/// <summary>Record the graphics command buffers used to draw the particles in the scene using instanced rendering.</summary>
/// <param name="commandBuffer">command buffer to be submitted to the graphics queue to record commands</param>
/// <param name="frameSlot">frame slot whose descriptor set and render snapshot are bound</param>
void VulkanSPHFluidSimulation::recordDrawMeshCommandBuffer(pvrvk::CommandBuffer commandBuffer, uint32_t frameSlot)
{
	pvr::utils::beginCommandBufferDebugLabel(commandBuffer, pvrvk::DebugUtilsLabel("Sphere"));

	// calculate the dynamic offset to use
	// enqueue the static states which wont be changed through out the frame
	commandBuffer->bindPipeline(_deviceResources->sphereDrawingPipeline);
	commandBuffer->bindDescriptorSet(pvrvk::PipelineBindPoint::e_GRAPHICS, _deviceResources->graphicsPipelineLayout, 0, _deviceResources->vectorGraphicsDescriptorSet[frameSlot], nullptr);

	const uint32_t meshId = _sphereScene->getNode(0).getObjectId();
	const pvr::assets::Mesh& mesh = _sphereScene->getMesh(meshId);

	commandBuffer->bindVertexBuffer(_deviceResources->sphereVertexBufferObject, 0, vertexBufferBindID);
	commandBuffer->bindVertexBuffer(_deviceResources->renderSnapshotBuffers[frameSlot], 0, instanceBufferBindID);
	commandBuffer->bindIndexBuffer(_deviceResources->sphereIndexBufferObject, 0, pvr::utils::convertToPVRVk(mesh.getFaces().getDataType()));
	commandBuffer->drawIndexed(0, mesh.getNumFaces() * 3, 0, 0, numberParticles);

	pvr::utils::endCommandBufferDebugLabel(commandBuffer);
}

/// <summary>Once the particle simulation time reaches the value in seconds simulationTimeUntilChangingBoundingX the bounding x limit for the simulation will be animated to animate the scene.</summary>
/// <param name="deltaTime">delta time in seconds</param>
void VulkanSPHFluidSimulation::animateSimulationBoundingX(float deltaTime)
{
	float boundingXLowerLimit = 0.0f;
	float boundingXUpperLimit = _initialBoundingX;
	_boundingXAnimationAccumulatedTime += deltaTime;

	if (_boundingXAnimationAccumulatedTime >= boundingXAnimationTime)
	{
		_boundingXGoingToLowerValue = !_boundingXGoingToLowerValue;
		_boundingXAnimationAccumulatedTime = 0.0f;
	}

	float factor = _boundingXAnimationAccumulatedTime / boundingXAnimationTime;
	factor = glm::clamp(factor, 0.0f, 1.0f);

	if (_boundingXGoingToLowerValue)
	{
		_upperBoundX = factor * boundingXLowerLimit + (1.0f - factor) * boundingXUpperLimit;
	}
	else
	{
		_upperBoundX = factor * boundingXUpperLimit + (1.0f - factor) * boundingXLowerLimit;
	}
}

/// <summary>Update for the given frame slot those compute and scene settings that change per frame. The caller must have waited for that slot's fences</summary>
/// <param name="frameSlot">frame slot whose uniform slices are written</param>
void VulkanSPHFluidSimulation::updateSettingsBufferViews(uint32_t frameSlot)
{
	// Update the compute simulation settings buffer
	float frameTime = float(getFrameTime());
	_accumulatedExecutionTime += frameTime * 0.001f;

	// Clamp max delta value to avoid large values which could drive the physical simulation wrong due to long loading times or update times in low end devices
	frameTime = glm::clamp(frameTime, 0.0f, 25.0f);

	// Delta time in the simulation has seconds as unit
	float deltaTime = frameTime * 0.001f;

	if (_accumulatedExecutionTime >= simulationTimeUntilChangingBoundingX)
	{
		animateSimulationBoundingX(deltaTime);
		_deviceResources->computeSimulationSettingsBufferView.getElementByName("upperBoundX", 0, frameSlot).setValue(_upperBoundX);
	}

	_deviceResources->computeSimulationSettingsBufferView.getElementByName("deltaTime", 0, frameSlot).setValue(deltaTime);

	// if the memory property flags used by the buffers' device memory does not contain e_HOST_COHERENT_BIT then we must flush the memory
	if (static_cast<uint32_t>(_deviceResources->computeSimulationSettingsBuffer->getDeviceMemory()->getMemoryFlags() & pvrvk::MemoryPropertyFlags::e_HOST_COHERENT_BIT) == 0)
	{
		_deviceResources->computeSimulationSettingsBuffer->getDeviceMemory()->flushRange(_deviceResources->computeSimulationSettingsBufferView.getDynamicSliceOffset(frameSlot),
			_deviceResources->computeSimulationSettingsBufferView.getDynamicSliceSize());
	}

	// Update the scene settings buffer
	_deviceResources->sceneSettingsBufferView.getElementByName("viewProjectionMatrix", 0, frameSlot).setValue(_viewProj);

	// if the memory property flags used by the buffers' device memory does not contain e_HOST_COHERENT_BIT then we must flush the memory
	if (static_cast<uint32_t>(_deviceResources->sceneSettingsBuffer->getDeviceMemory()->getMemoryFlags() & pvrvk::MemoryPropertyFlags::e_HOST_COHERENT_BIT) == 0)
	{
		_deviceResources->sceneSettingsBuffer->getDeviceMemory()->flushRange(
			_deviceResources->sceneSettingsBufferView.getDynamicSliceOffset(frameSlot), _deviceResources->sceneSettingsBufferView.getDynamicSliceSize());
	}
}

/// <summary>Code in initApplication() will be called by Shell once per run, before the rendering context is created.
/// Used to initialize variables that are not dependent on it (e.g. external modules, loading meshes, etc.)
/// If the rendering context is lost, initApplication() will not be called again.</summary>
/// <returns>Return Result::Success if no error occurred.</returns>
pvr::Result VulkanSPHFluidSimulation::initApplication()
{
	_frameSlot = 0;
	_framesInFlight = 1;

	_boundingXGoingToLowerValue = true;
	_boundingXAnimationAccumulatedTime = 0.0f;
	_accumulatedExecutionTime = 0.0f;

	// Load the scene
	_sphereScene = pvr::assets::loadModel(*this, SphereModelFile);

	for (uint32_t i = 0; i < _sphereScene->getNumMeshes(); ++i)
	{
		_sphereScene->getMesh(i).setVertexAttributeIndex("POSITION0", Attributes::VertexArray);
		_sphereScene->getMesh(i).setVertexAttributeIndex("NORMAL0", Attributes::NormalArray);
		_sphereScene->getMesh(i).setVertexAttributeIndex("UV0", Attributes::TexCoordArray);
	}

	return pvr::Result::Success;
}

/// <summary>Code in quitApplication() will be called by PVRShell once per run, just before exiting the program.
///	If the rendering context is lost, quitApplication() will not be called.</summary>
/// <returns>Return Result::Success if no error occurred.</returns>
pvr::Result VulkanSPHFluidSimulation::quitApplication()
{
	_sphereScene.reset();
	return pvr::Result::Success;
}

/// <summary>Code in initView() will be called by Shell upon initialization or after a change in the rendering context.
/// Used to initialize variables that are dependent on the rendering context (e.g. textures, vertex buffers, etc.).</summary>
/// <returns>Return Result::Success if no error occurred.</returns>
pvr::Result VulkanSPHFluidSimulation::initView()
{
	_deviceResources = std::make_unique<DeviceResources>();

	// Create Vulkan 1.0 instance and retrieve compatible physical devices
	pvr::utils::VulkanVersion VulkanVersion(1, 1, 0);
	pvr::utils::InstanceExtensions instanceExtensions(VulkanVersion);
	instanceExtensions.removeExtension(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
	_deviceResources->instance = pvr::utils::createInstance(this->getApplicationName(), VulkanVersion, instanceExtensions);

	if (_deviceResources->instance->getNumPhysicalDevices() == 0)
	{
		setExitMessage("Unable not find a compatible Vulkan physical device.");
		return pvr::Result::UnknownError;
	}

	std::vector<std::string> vectorExtensionNames{ VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME };

	std::vector<int> vectorPhysicalDevicesIndex = pvr::utils::validatePhysicalDeviceExtensions(_deviceResources->instance, vectorExtensionNames);

	if (vectorPhysicalDevicesIndex.size() == 0)
	{
		throw pvrvk::ErrorExtensionNotPresent(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
	}

	// Create the surface
	pvrvk::Surface surface =
		pvr::utils::createSurface(_deviceResources->instance, _deviceResources->instance->getPhysicalDevice(0), this->getWindow(), this->getDisplay(), this->getConnection());

	// Create a default set of debug utils messengers or debug callbacks using either VK_EXT_debug_utils or VK_EXT_debug_report respectively
	_deviceResources->debugUtilsCallbacks = pvr::utils::createDebugUtilsCallbacks(_deviceResources->instance);

	//const pvr::utils::QueuePopulateInfo queuePopulateInfo = { pvrvk::QueueFlags::e_GRAPHICS_BIT, surface };
	pvr::utils::QueuePopulateInfo queueCreateInfos[] =
	{
		{ pvrvk::QueueFlags::e_GRAPHICS_BIT, surface }, // Queue 0 for Graphics
		{ pvrvk::QueueFlags::e_COMPUTE_BIT } // Queue 1 For Compute
	};

	pvr::utils::DeviceExtensions deviceExtensions = pvr::utils::DeviceExtensions();
	for (const std::string& extensionName : vectorExtensionNames)
	{
		deviceExtensions.addExtension(extensionName);
	}

	// Get the physical device features for all of the raytracing extensions through a continual pNext chain
	VkPhysicalDeviceFeatures2 deviceFeatures{ static_cast<VkStructureType>(pvrvk::StructureType::e_PHYSICAL_DEVICE_FEATURES_2) };

	// Raytracing Pipeline Features
	VkPhysicalDeviceSynchronization2FeaturesKHR physicalDeviceSynchronization2FeaturesKHR{ static_cast<VkStructureType>(pvrvk::StructureType::e_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES) };
	deviceFeatures.pNext = &physicalDeviceSynchronization2FeaturesKHR;

	// Fill in all of these device features with one call
	_deviceResources->instance->getVkBindings().vkGetPhysicalDeviceFeatures2(_deviceResources->instance->getPhysicalDevice(vectorPhysicalDevicesIndex[0])->getVkHandle(), &deviceFeatures);

	// Add these device features to the physical device, since they're all connected by a pNext chain, we only need to explicitly attach the top feature
	deviceExtensions.addExtensionFeatureVk<VkPhysicalDeviceSynchronization2FeaturesKHR>(&physicalDeviceSynchronization2FeaturesKHR);

	// create device and queues
	pvr::utils::QueueAccessInfo queueAccessInfos[2];
	_deviceResources->device =
		pvr::utils::createDeviceAndQueues(_deviceResources->instance->getPhysicalDevice(vectorPhysicalDevicesIndex[0]), queueCreateInfos, 2, queueAccessInfos, deviceExtensions);

	_deviceResources->graphicsQueue = _deviceResources->device->getQueue(queueAccessInfos[0].familyId, queueAccessInfos[0].queueId);
	_deviceResources->graphicsQueue->setObjectName("GraphicsQueue");

	if (queueAccessInfos[1].familyId != static_cast<uint32_t>(-1) && queueAccessInfos[1].queueId != static_cast<uint32_t>(-1))
	{
		Log(LogLevel::Information, "Multiple queues support e_GRAPHICS_BIT + e_COMPUTE_BIT + WSI. These queues will be used to ping-pong work each frame");

		_deviceResources->computeQueue = _deviceResources->device->getQueue(queueAccessInfos[1].familyId, queueAccessInfos[1].queueId);
		_deviceResources->computeQueue->setObjectName("ComputeQueue");
	}
	else
	{
		Log(LogLevel::Information, "Only a single queue supports e_GRAPHICS_BIT + e_COMPUTE_BIT + WSI");

		_deviceResources->computeQueue = _deviceResources->graphicsQueue;
	}

	_queueFamilyIndices = { _deviceResources->graphicsQueue->getFamilyIndex(), _deviceResources->computeQueue->getFamilyIndex() };
	Log(LogLevel::Information, "SPH queue families: graphics %u, compute %u (%s sharing for cross-queue buffers)", _queueFamilyIndices[0], _queueFamilyIndices[1],
		_queueFamilyIndices[0] == _queueFamilyIndices[1] ? "exclusive" : "concurrent");

	pvr::utils::beginQueueDebugLabel(_deviceResources->graphicsQueue, pvrvk::DebugUtilsLabel("initView"));

	_deviceResources->vmaAllocator = pvr::utils::vma::createAllocator(pvr::utils::vma::AllocatorCreateInfo(_deviceResources->device));

	pvrvk::SurfaceCapabilitiesKHR surfaceCapabilities = _deviceResources->instance->getPhysicalDevice(0)->getSurfaceCapabilities(surface);

	// validate the supported swapchain image usage
	pvrvk::ImageUsageFlags swapchainImageUsage = pvrvk::ImageUsageFlags::e_COLOR_ATTACHMENT_BIT;

	if (pvr::utils::isImageUsageSupportedBySurface(surfaceCapabilities, pvrvk::ImageUsageFlags::e_TRANSFER_SRC_BIT))
	{
		swapchainImageUsage |= pvrvk::ImageUsageFlags::e_TRANSFER_SRC_BIT;
	}

	// Create the swapchain, on screen framebuffers and renderpass
	auto swapChainCreateOutput = pvr::utils::createSwapchainRenderpassFramebuffers(_deviceResources->device, surface, getDisplayAttributes(),
		pvr::utils::CreateSwapchainParameters().setAllocator(_deviceResources->vmaAllocator).setColorImageUsageFlags(swapchainImageUsage));
	_deviceResources->swapchain = swapChainCreateOutput.swapchain;

	_deviceResources->onScreenFramebuffer = swapChainCreateOutput.framebuffer;

	_swapchainLength = _deviceResources->swapchain->getSwapchainLength();
	_framesInFlight = std::min(maxFramesInFlight, _swapchainLength);
	Log(LogLevel::Information, "SPH swapchain images: %u, frames in flight: %u", _swapchainLength, _framesInFlight);

	// Create the command pools and descriptor set pool
	_deviceResources->commandPool = _deviceResources->device->createCommandPool(pvrvk::CommandPoolCreateInfo(_deviceResources->graphicsQueue->getFamilyIndex()));
	_deviceResources->commandPool->setObjectName("Main Command Pool");
	_deviceResources->computeCommandPool = _deviceResources->device->createCommandPool(pvrvk::CommandPoolCreateInfo(_deviceResources->computeQueue->getFamilyIndex()));
	_deviceResources->computeCommandPool->setObjectName("Compute Command Pool");

	// Create the pipeline cache
	_deviceResources->pipelineCache = _deviceResources->device->createPipelineCache();

	// Allocate all the Vulkan resources related resources (command buffers, semaphores and fences)
	_deviceResources->presentationSemaphores.resize(_swapchainLength);
	for (uint32_t i = 0; i < _swapchainLength; ++i)
	{
		_deviceResources->presentationSemaphores[i] = _deviceResources->device->createSemaphore();
		_deviceResources->presentationSemaphores[i]->setObjectName("PresentationSemaphoreSwapchainImage" + std::to_string(i));
	}

	_deviceResources->imageAcquiredSemaphores.resize(_framesInFlight);
	_deviceResources->computeSemaphores.resize(_framesInFlight);
	_deviceResources->computeFences.resize(_framesInFlight);
	_deviceResources->graphicsFences.resize(_framesInFlight);
	_deviceResources->computeCommandBuffers.resize(_framesInFlight);
	_deviceResources->graphicsCommandBuffers.resize(_framesInFlight * _swapchainLength);

	for (uint32_t i = 0; i < _framesInFlight; ++i)
	{
		_deviceResources->computeCommandBuffers[i] = _deviceResources->computeCommandPool->allocateCommandBuffer();
		_deviceResources->computeCommandBuffers[i]->setObjectName("ComputeCommandBufferFrameSlot" + std::to_string(i));
		_deviceResources->computeCommandBuffers[i]->setVKSynchronization2IsSupported(true);

		for (uint32_t image = 0; image < _swapchainLength; ++image)
		{
			pvrvk::CommandBuffer& commandBuffer = _deviceResources->graphicsCommandBuffers[i * _swapchainLength + image];
			commandBuffer = _deviceResources->commandPool->allocateCommandBuffer();
			commandBuffer->setObjectName("MainCommandBufferFrameSlot" + std::to_string(i) + "Image" + std::to_string(image));
		}

		_deviceResources->computeSemaphores[i] = _deviceResources->device->createSemaphore();
		_deviceResources->imageAcquiredSemaphores[i] = _deviceResources->device->createSemaphore();
		_deviceResources->computeSemaphores[i]->setObjectName("ComputeSemaphoreFrameSlot" + std::to_string(i));
		_deviceResources->imageAcquiredSemaphores[i]->setObjectName("ImageAcquiredSemaphoreFrameSlot" + std::to_string(i));

		_deviceResources->graphicsFences[i] = _deviceResources->device->createFence(pvrvk::FenceCreateFlags::e_SIGNALED_BIT);
		_deviceResources->computeFences[i] = _deviceResources->device->createFence(pvrvk::FenceCreateFlags::e_SIGNALED_BIT);
		_deviceResources->graphicsFences[i]->setObjectName(std::string("Graphics Fence Frame Slot [") + std::to_string(i) + "]");
		_deviceResources->computeFences[i]->setObjectName(std::string("Compute Fence Frame Slot [") + std::to_string(i) + "]");
	}

	// Create a single time submit command buffer for uploading resources
	pvrvk::CommandBuffer uploadBuffer = _deviceResources->commandPool->allocateCommandBuffer();
	uploadBuffer->setObjectName("InitView : Upload Command Buffer");
	uploadBuffer->begin(pvrvk::CommandBufferUsageFlags::e_ONE_TIME_SUBMIT_BIT);

	// Build all the resources used in the sample
	buildDescriptorPool();
	buildComputeDescriptorSetLayout();
	buildSphereParticleDescriptorSetLayout();
	buildComputePipelines();
	buildParticleBuffer(uploadBuffer);
	buildGridBuffers();
	buildRenderSnapshotBuffers();
	buildParticleSimulationSettingsBuffer();
	buildParticleDrawingBuffer();
	updateComputeDescriptorSet();
	updateGraphicsDescriptorSet();
	buildSphereVertexIndexBuffer(uploadBuffer);
	buildSphereDrawingPipeline();

	// create the image samplers
	uploadBuffer->end();

	pvr::utils::beginQueueDebugLabel(_deviceResources->graphicsQueue, pvrvk::DebugUtilsLabel("Batching Application Resource Upload"));

	pvrvk::SubmitInfo submitInfo;
	submitInfo.commandBuffers = &uploadBuffer;
	submitInfo.numCommandBuffers = 1;
	_deviceResources->graphicsQueue->submit(&submitInfo, 1);
	_deviceResources->graphicsQueue->waitIdle();

	pvr::utils::endQueueDebugLabel(_deviceResources->graphicsQueue);

	//  Initialize UIRenderer
	_deviceResources->uiRenderer.init(getWidth(), getHeight(), isFullScreen(), _deviceResources->onScreenFramebuffer[0]->getRenderPass(), 0,
		getBackBufferColorspace() == pvr::ColorSpace::sRGB, _deviceResources->commandPool, _deviceResources->graphicsQueue);

	_deviceResources->uiRenderer.getDefaultTitle()->setText("SPH fluid simulation");
	_deviceResources->uiRenderer.getDefaultTitle()->commitUpdates();

	// Is the screen rotated
	const bool bRotate = this->isScreenRotated();
	
	float fov = (40.0f * glm::pi<float>()) / 180.0f; // Angle in radians
	float nearPlane = 0.1f;
	float farPlane = 1000.0f;	

	_viewProj = (bRotate ? pvr::math::perspectiveFov(pvr::Api::Vulkan, fov, static_cast<float>(this->getHeight()), static_cast<float>(this->getWidth()), nearPlane, farPlane, 0.0f)
						 : pvr::math::perspectiveFov(pvr::Api::Vulkan, fov, static_cast<float>(this->getWidth()), static_cast<float>(this->getHeight()), nearPlane, farPlane));

	glm::vec3 from = glm::vec3(0.0f, 2.5f, 10.0f);
	glm::vec3 to = glm::vec3(0.0f, -4.0f, 0.0f);
	glm::vec3 up = glm::vec3(0.0f, 1.0f, 0.0f);
	_viewProj = _viewProj * glm::lookAt(from, to, up);

	// record the command buffers for both graphics and compute
	recordGraphicsCommandBuffer();
	recordComputeCommandBuffer();

	pvr::utils::endQueueDebugLabel(_deviceResources->graphicsQueue);

	return pvr::Result::Success;
}

/// <summary>Code in releaseView() will be called by PVRShell when the application quits or before a change in the rendering context.</summary>
/// <returns>Return Result::Success if no error occurred.</returns>
pvr::Result VulkanSPHFluidSimulation::releaseView()
{
	_deviceResources.reset();
	return pvr::Result::Success;
}

/// <summary>Main rendering loop function of the program. The shell will call this function every frame.</summary>
/// <returns>Return Result::Success if no error occurred.</returns>
pvr::Result VulkanSPHFluidSimulation::renderFrame()
{
	pvr::utils::beginQueueDebugLabel(_deviceResources->graphicsQueue, pvrvk::DebugUtilsLabel("renderFrame"));

	// Everything this slot owns (semaphores, command buffers, uniform slices, descriptor sets and render snapshot) is free once both fences signal
	const uint32_t frameSlot = _frameSlot;
	_deviceResources->graphicsFences[frameSlot]->wait();
	_deviceResources->graphicsFences[frameSlot]->reset();
	_deviceResources->computeFences[frameSlot]->wait();
	_deviceResources->computeFences[frameSlot]->reset();

	_deviceResources->swapchain->acquireNextImage(uint64_t(-1), _deviceResources->imageAcquiredSemaphores[frameSlot]);

	const uint32_t swapchainIndex = _deviceResources->swapchain->getSwapchainIndex();

	updateSettingsBufferViews(frameSlot);

	pvr::utils::beginQueueDebugLabel(_deviceResources->graphicsQueue, pvrvk::DebugUtilsLabel("Submitting per frame command buffers"));

	// Compute frames run in submission order on the compute queue. Graphics never reads the simulation buffer, only this slot's snapshot,
	// whose previous reader is protected by this slot's graphics fence, so compute does not wait on graphics
	pvrvk::SubmitInfo submitInfoCompute;
	submitInfoCompute.commandBuffers = &_deviceResources->computeCommandBuffers[frameSlot];
	submitInfoCompute.numCommandBuffers = 1;
	submitInfoCompute.signalSemaphores = &_deviceResources->computeSemaphores[frameSlot];
	submitInfoCompute.numSignalSemaphores = 1;
	_deviceResources->computeQueue->submit(&submitInfoCompute, 1, _deviceResources->computeFences[frameSlot]);

	// For the graphics queue command buffer, wait for both the compute semaphore and the swapchain image acquire semaphore to be signaled 
	// before doing any vertex shader work, and on completion signal the presentationSemaphores semaphore
	pvrvk::SubmitInfo submitInfo;
	// e_VERTEX_INPUT_BIT: the render snapshot is read as an instance vertex attribute, which is fetched before vertex shading
	const pvrvk::PipelineStageFlags pipeWaitStageFlags[] = { pvrvk::PipelineStageFlags::e_VERTEX_INPUT_BIT, pvrvk::PipelineStageFlags::e_COLOR_ATTACHMENT_OUTPUT_BIT };
	
	std::array<pvrvk::Semaphore, 2> graphicsWaitSemaphores = { _deviceResources->computeSemaphores[frameSlot], _deviceResources->imageAcquiredSemaphores[frameSlot] };
	submitInfo.waitSemaphores = graphicsWaitSemaphores.data();
	submitInfo.numWaitSemaphores = 2;
	submitInfo.waitDstStageMask = &pipeWaitStageFlags[0];
	submitInfo.numCommandBuffers = 1;
	submitInfo.commandBuffers = &_deviceResources->graphicsCommandBuffers[frameSlot * _swapchainLength + swapchainIndex];
	submitInfo.signalSemaphores = &_deviceResources->presentationSemaphores[swapchainIndex];
	submitInfo.numSignalSemaphores = 1;
	_deviceResources->graphicsQueue->submit(&submitInfo, 1, _deviceResources->graphicsFences[frameSlot]);

	pvr::utils::endQueueDebugLabel(_deviceResources->graphicsQueue);

	if (this->shouldTakeScreenshot())
	{
		pvr::utils::takeScreenshot(_deviceResources->graphicsQueue, _deviceResources->commandPool, _deviceResources->swapchain, swapchainIndex, this->getScreenshotFileName(),
			_deviceResources->vmaAllocator, _deviceResources->vmaAllocator);
	}

	// Once the presentationSemaphores semaphore has been signalled, submit the present command to show the contents in the backbuffer on the screen
	pvr::utils::beginQueueDebugLabel(_deviceResources->graphicsQueue, pvrvk::DebugUtilsLabel("Presenting swapchain image to the screen"));

	pvrvk::PresentInfo presentInfo;
	presentInfo.swapchains = &_deviceResources->swapchain;
	presentInfo.numSwapchains = 1;
	presentInfo.waitSemaphores = &_deviceResources->presentationSemaphores[swapchainIndex];
	presentInfo.numWaitSemaphores = 1;
	presentInfo.imageIndices = &swapchainIndex;
	_deviceResources->graphicsQueue->present(presentInfo);

	pvr::utils::endQueueDebugLabel(_deviceResources->graphicsQueue);

	_frameSlot = (frameSlot + 1) % _framesInFlight;

	return pvr::Result::Success;
}

/// <summary>Record one graphics command buffer per (frame slot, swapchain image) pair. Each binds its slot's descriptor set and render snapshot and its image's framebuffer</summary>
void VulkanSPHFluidSimulation::recordGraphicsCommandBuffer()
{
	pvrvk::ClearValue clearValues[2] = { pvrvk::ClearValue(0.0f, 0.45f, 0.41f, 1.f), pvrvk::ClearValue(1.f, 0u) };

	for (uint32_t slot = 0; slot < _framesInFlight; ++slot)
	{
		for (uint32_t image = 0; image < _swapchainLength; ++image)
		{
			pvrvk::CommandBuffer& commandBuffer = _deviceResources->graphicsCommandBuffers[slot * _swapchainLength + image];

			commandBuffer->begin();
			pvr::utils::beginCommandBufferDebugLabel(commandBuffer, pvrvk::DebugUtilsLabel("Render Frame Commands"));

			commandBuffer->beginRenderPass(_deviceResources->onScreenFramebuffer[image], pvrvk::Rect2D(0, 0, getWidth(), getHeight()), true, clearValues, ARRAY_SIZE(clearValues));

			recordDrawMeshCommandBuffer(commandBuffer, slot);

			// record the ui renderer commands
			_deviceResources->uiRenderer.beginRendering(commandBuffer);
			_deviceResources->uiRenderer.getDefaultTitle()->render();
			_deviceResources->uiRenderer.getSdkLogo()->render();
			_deviceResources->uiRenderer.endRendering();

			commandBuffer->endRenderPass();

			pvr::utils::endCommandBufferDebugLabel(commandBuffer);

			commandBuffer->end();
		}
	}
}

/// <summary>This function must be implemented by the user of the shell. The user should return its pvr::Shell object defining the behaviour of the application.</summary>
/// <returns>Return a unique ptr to the demo supplied by the user.</returns>
std::unique_ptr<pvr::Shell> pvr::newDemo() { return std::make_unique<VulkanSPHFluidSimulation>(); }
