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

layout(std430, set = 0, binding = 4) buffer CellOffsetBuffer
{
	uint cellOffset[];
};

layout(std430, set = 0, binding = 5) buffer SortedIndicesBuffer
{
	uint sortedIndices[];
};

layout(std430, set = 0, binding = 7) readonly buffer ParticleCellBuffer
{
	uint particleCell[];
};

layout(local_size_x = 128, local_size_y = 1, local_size_z = 1) in;

// Scatter each particle index into its cell's contiguous slot in sortedIndices (counting sort body), using the cell the particle is counted in
void main()
{
	uint i = gl_GlobalInvocationID.x;
	if (i >= uint(numberParticles)) { return; }

	uint destination = atomicAdd(cellOffset[particleCell[i]], 1u);
	sortedIndices[destination] = i;
}
