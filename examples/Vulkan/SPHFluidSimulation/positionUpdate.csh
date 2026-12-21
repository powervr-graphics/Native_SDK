#version 320 es

// Uniform buffer to set the ambient occlusion parameters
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

layout(std430, set = 0, binding = 6) readonly buffer UpdatedVelocityBuffer
{
	vec4 updatedVelocities[];
};

layout(std430, set = 0, binding = 2) buffer CellCountBuffer
{
	uint cellCount[];
};

// Cell each particle is currently counted in; reading it back keeps the incremental counts exactly consistent with the scatter pass
layout(std430, set = 0, binding = 7) buffer ParticleCellBuffer
{
	uint particleCell[];
};

layout(local_size_x = 128, local_size_y = 1, local_size_z = 1) in;

int cellIndex(vec3 position)
{
	ivec3 cell = ivec3(floor((position - vec3(gridMinX, gridMinY, gridMinZ)) / cellSize));
	cell = clamp(cell, ivec3(0), ivec3(gridDimX - 1, gridDimY - 1, gridDimZ - 1));
	return cell.x + cell.y * gridDimX + cell.z * gridDimX * gridDimY;
}

void main()
{
	uint index = gl_GlobalInvocationID.x;
	if (index >= uint(numberParticles)) { return; }
	int i = int(index);

	int oldCell = int(particleCell[i]);
	vec3 velocity         = updatedVelocities[i].xyz;
	vec3 positionDensity  = particles[i].positionDensity.xyz + velocity * deltaTime;

	if (positionDensity.x < lowerBoundX)
	{
		positionDensity.x = lowerBoundX;
		velocity.x = -1.0 * velocity.x * speedDecay;
	}
	
	if (positionDensity.x > upperBoundX)
	{
		positionDensity.x = upperBoundX;
		velocity.x = -1.0 * velocity.x * speedDecay;
	}

	if (positionDensity.y < lowerBoundY)
	{
		positionDensity.y = lowerBoundY;
		velocity.y = -1.0 * velocity.y * speedDecay;
	}

	if (positionDensity.z < lowerBoundZ)
	{
		positionDensity.z = lowerBoundZ;
		velocity.z = -1.0 * velocity.z * speedDecay;
	}

	if (positionDensity.z > upperBoundZ)
	{
		positionDensity.z = upperBoundZ;
		velocity.z = -1.0 * velocity.z * speedDecay;
	}

	int newCell = cellIndex(positionDensity);
	if (oldCell != newCell)
	{
		atomicAdd(cellCount[oldCell], 0xffffffffu);
		atomicAdd(cellCount[newCell], 1u);
		particleCell[i] = uint(newCell);
	}

	particles[i].positionDensity = vec4(positionDensity.xyz, 0.0);
	particles[i].velocityPressure.xyz = velocity;
}
