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

layout(std430, set = 0, binding = 1) readonly buffer Particle
{
	ParticleStruct particles[];
};

layout(std430, set = 0, binding = 2) buffer CellCountBuffer
{
	uint cellCount[];
};

layout(std430, set = 0, binding = 3) buffer CellStartBuffer
{
	uint cellStart[];
};

layout(std430, set = 0, binding = 5) buffer SortedIndicesBuffer
{
	uint sortedIndices[];
};

layout(std430, set = 0, binding = 6) writeonly buffer UpdatedVelocityBuffer
{
	vec4 updatedVelocities[];
};

#define PI 3.141592653589793

layout(local_size_x = 128, local_size_y = 1, local_size_z = 1) in;

// This shader computes the pressure force and viscosity force. For more information see Algorithm 1 or equations 2.8 and 2.11 in
// "Accelerating Fluids Simulation Using SPH and Implementation on GPU" (http://uu.diva-portal.org/smash/get/diva2:885188/FULLTEXT01.pdf)
// To compute pressure force the gradient of the spiky smoothing kernel is applied
// To compute viscosity force the Laplacian of the spiky smoothing kernel is applied

// The neighbour search is accelerated with a uniform grid: each particle only inspects the 3x3x3 block of cells around it instead of every particle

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

void main()
{
	uint i = gl_GlobalInvocationID.x;
	if (i >= uint(numberParticles)) { return; }

	vec3 positionI = particles[i].positionDensity.xyz;
	vec3 velocityI = particles[i].velocityPressure.xyz;
	float particleIPressure = particles[i].velocityPressure.w;

	float coreRadiusSquared = coreRadius * coreRadius;
	vec3 pressureForceAccumulated = vec3(0.0);
	vec3 viscosityForceAccumulated = vec3(0.0);

	ivec3 baseCell = cellCoord(positionI);

	for (int dz = -1; dz <= 1; ++dz)
	{
		for (int dy = -1; dy <= 1; ++dy)
		{
			for (int dx = -1; dx <= 1; ++dx)
			{
				ivec3 c = baseCell + ivec3(dx, dy, dz);
				if (c.x < 0 || c.y < 0 || c.z < 0 || c.x >= gridDimX || c.y >= gridDimY || c.z >= gridDimZ) { continue; }

				int cell = cellIndex(c);
				uint start = cellStart[cell];
				uint count = cellCount[cell];

				for (uint s = 0u; s < count; ++s)
				{
					uint j = sortedIndices[start + s];
					if (j == i) { continue; }

					vec3 particleDirectionJToI = positionI - particles[j].positionDensity.xyz;
					float particleDistanceSq = dot(particleDirectionJToI, particleDirectionJToI);

					if (particleDistanceSq < coreRadiusSquared && particleDistanceSq > 0.0)
					{
						float particleDistance = sqrt(particleDistanceSq);
						float particleJDensity = particles[j].positionDensity.w;
						float particleJPressure = particles[j].velocityPressure.w;
						float term = coreRadius - particleDistance;

						pressureForceAccumulated += ((particleIPressure + particleJPressure) / (2.0 * particleJDensity)) * (particleDirectionJToI / particleDistance) * (term * term);

						vec3 velocityVectorItoJ = particles[j].velocityPressure.xyz - velocityI;
						viscosityForceAccumulated += (velocityVectorItoJ / particleJDensity) * term;
					}
				}
			}
		}
	}

	if (any(isnan(pressureForceAccumulated)))
	{
		pressureForceAccumulated = vec3(0.0);
	}
	if (any(isnan(viscosityForceAccumulated)))
	{
		viscosityForceAccumulated = vec3(0.0);
	}

	float coreRadiusPow3 = coreRadius * coreRadius * coreRadius;
	float coreRadiusPow6 = coreRadiusPow3 * coreRadiusPow3;
	float kernelLastPart = mass * (45.0 / (PI * coreRadiusPow6));

	vec3 acc = (pressureForceAccumulated * kernelLastPart) + (fluidViscosity * viscosityForceAccumulated * kernelLastPart) + gravity;
	vec3 velocity = velocityI + deltaTime * acc;
	updatedVelocities[i] = vec4(velocity, 0.0);
}
