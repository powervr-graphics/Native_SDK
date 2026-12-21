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

struct ParticleStruct
{
	vec4 positionDensity;  // Particle position in xyz fields, particle density in w field
	vec4 velocityPressure; // Particle velocity in xyz fields, particle pressure in w field
};

layout(std430, set = 0, binding = 1) buffer Particle
{
	ParticleStruct particles[];
};

layout(std430, set = 0, binding = 2) buffer CellCountBuffer
{
	uint cellCount[];
};

layout(std430, set = 0, binding = 7) writeonly buffer ParticleCellBuffer
{
	uint particleCell[];
};

layout(local_size_x = 128, local_size_y = 1, local_size_z = 1) in;

// Map a world space position to a grid cell, clamping particles that leave the grid into the boundary cells
ivec3 cellCoord(vec3 position)
{
	ivec3 c = ivec3(floor((position - vec3(gridMinX, gridMinY, gridMinZ)) / cellSize));
	return clamp(c, ivec3(0), ivec3(gridDimX - 1, gridDimY - 1, gridDimZ - 1));
}

int cellIndex(ivec3 c)
{
	return c.x + c.y * gridDimX + c.z * gridDimX * gridDimY;
}

// Count how many particles fall into each grid cell and record each particle's cell for the integration and scatter passes
void main()
{
	uint i = gl_GlobalInvocationID.x;
	if (i >= uint(numberParticles)) { return; }

	int cell = cellIndex(cellCoord(particles[i].positionDensity.xyz));
	particleCell[i] = uint(cell);
	atomicAdd(cellCount[cell], 1u);
}
