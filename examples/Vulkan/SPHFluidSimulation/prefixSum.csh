#version 320 es

// Uniform buffer with the particle simulation settings. The layout must match every other compute shader
layout(set = 0, binding = 0) uniform computeSimulationSettingsBuffer
{
	int numberParticles;    // Number of particles in the simulation
	float deltaTime;        // Delta time each frame in seconds
	float lowerBoundX;      // Bounds in the x dimension for the volume where the particle simulation is being performed
	float upperBoundX;      // Bounds in the x dimension for the volume where the particle simulation is being performed
	float lowerBoundY;      // Bounds in the y dimension for the volume where the particle simulation is being performed
	float upperBoundY;      // Bounds in the y dimension for the volume where the particle simulation is being performed
	float lowerBoundZ;      // Bounds in the z dimension for the volume where the particle simulation is being performed
	float upperBoundZ;      // Bounds in the z dimension for the volume where the particle simulation is being performed
	float radius;           // Particle radius
	float coreRadius;       // Particle core radius
	float mass;             // Particle mass
	float fluidRestDensity; // Particle rest density
	float fluidStiffness;   // Fluid stiffness
	float fluidViscosity;   // Fluid viscosity
	float speedDecay;       // Particle speed decay
	float cellSize;         // Uniform grid cell size (equal to the core radius)
	float gridMinX;         // Uniform grid lower corner in the x dimension
	float gridMinY;         // Uniform grid lower corner in the y dimension
	float gridMinZ;         // Uniform grid lower corner in the z dimension
	int gridDimX;           // Number of grid cells in the x dimension
	int gridDimY;           // Number of grid cells in the y dimension
	int gridDimZ;           // Number of grid cells in the z dimension
	int numberCells;        // Total number of grid cells (gridDimX * gridDimY * gridDimZ)
	vec3 gravity;           // Particle gravity
};

layout(std430, set = 0, binding = 2) buffer CellCountBuffer
{
	uint cellCount[];
};

layout(std430, set = 0, binding = 3) buffer CellStartBuffer
{
	uint cellStart[];
};

layout(std430, set = 0, binding = 4) buffer CellOffsetBuffer
{
	uint cellOffset[];
};

#define SCAN_GROUP_SIZE 128

layout(local_size_x = SCAN_GROUP_SIZE, local_size_y = 1, local_size_z = 1) in;

shared uint temp[SCAN_GROUP_SIZE];
shared uint blockOffset;
shared uint blockTotal;

// Exclusive prefix sum of cellCount into cellStart (and a mutable copy cellOffset used by the scatter pass)
// A single workgroup walks the whole cell array in blocks, keeping a running offset across blocks
void main()
{
	uint tid = gl_LocalInvocationID.x;

	if (tid == 0u) { blockOffset = 0u; }
	barrier();

	uint n = uint(numberCells);

	for (uint base = 0u; base < n; base += uint(SCAN_GROUP_SIZE))
	{
		uint idx = base + tid;
		uint v = (idx < n) ? cellCount[idx] : 0u;
		temp[tid] = v;
		barrier();

		for (uint offset = 1u; offset < uint(SCAN_GROUP_SIZE); offset <<= 1u)
		{
			uint scanIndex = (tid + 1u) * (offset * 2u) - 1u;
			if (scanIndex < uint(SCAN_GROUP_SIZE)) { temp[scanIndex] += temp[scanIndex - offset]; }
			barrier();
		}

		if (tid == 0u)
		{
			blockTotal = temp[SCAN_GROUP_SIZE - 1];
			temp[SCAN_GROUP_SIZE - 1] = 0u;
		}
		barrier();

		for (uint offset = uint(SCAN_GROUP_SIZE) / 2u; offset > 0u; offset >>= 1u)
		{
			uint scanIndex = (tid + 1u) * (offset * 2u) - 1u;
			if (scanIndex < uint(SCAN_GROUP_SIZE))
			{
				uint leftTotal = temp[scanIndex - offset];
				temp[scanIndex - offset] = temp[scanIndex];
				temp[scanIndex] += leftTotal;
			}
			barrier();
		}

		uint exclusive = blockOffset + temp[tid];
		if (idx < n)
		{
			cellStart[idx] = exclusive;
			cellOffset[idx] = exclusive;
		}
		barrier();

		if (tid == 0u) { blockOffset += blockTotal; }
		barrier();
	}
}
