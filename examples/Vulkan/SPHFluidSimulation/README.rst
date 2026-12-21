==================
SPHFluidSimulation
==================

.. figure:: ./SPHFluidSimulation.png
   :alt: A shallow pool of colourful spheres in the SPH fluid simulation

This example shows a GPU-driven fluid simulation that uses Vulkan compute,
``VK_KHR_synchronization2`` barriers, and compute work that can overlap
rendering.

API
---
* Vulkan

Description
-----------

The demo simulates 4,096 particles with smoothed particle hydrodynamics (SPH)
and draws them as spheres. After about 10 seconds, one side of the container
starts moving back and forth to keep the fluid in motion. The simulation stays
on the GPU every frame.

Vulkan features
---------------

* **VK_KHR_synchronization2** - ``vkCmdPipelineBarrier2`` buffer barriers
  specify the pipeline stage and access type for each dependency between the
  clear, compute, and copy passes.
* **Graphics and compute queue overlap** - The demo uses a compute queue when
  one is available. Compute writes a particle snapshot, and graphics waits on a
  semaphore before reading it. The next simulation step can then run while the
  current frame is being drawn.
* **Compute shaders** - A 128-thread exclusive prefix scan in shared memory and
  atomic counting sort build a uniform grid. The density and force passes then
  check only the 3x3x3 neighbouring cells instead of every particle pair.
* **Instanced rendering** - One indexed draw renders every particle sphere,
  reading each sphere's position from the snapshot buffer.

PowerVR relevance
-----------------

PowerVR GPUs use tile-based deferred rendering, which reduces external memory
bandwidth. The simulation's bounded uniform grid stores particles from each
cell together, so neighbour lookups read memory in a mostly sequential pattern.
Incremental cell updates also avoid rebuilding all cell counts every frame.
Separate compute and graphics queues let the GPU overlap simulation and
rendering when the device supports it.

Controls
--------
- Quit- Close the application