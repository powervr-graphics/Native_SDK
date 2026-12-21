/**********************************************************************************************/ /*!
@File           nsr_portable.comp
@Copyright      Copyright (c) Imagination Technologies Ltd. All Rights Reserved
                Subject to NDA. For evaluation use only. Patent protected.
@License        Strictly Confidential.
*/ /***********************************************************************************************/

#version 450
#pragma use_vulkan_memory_model
#extension GL_KHR_shader_subgroup_basic : enable
#extension GL_EXT_scalar_block_layout : enable
#extension GL_KHR_memory_scope_semantics : enable
#extension GL_KHR_cooperative_matrix : enable
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : enable
#extension GL_EXT_shader_explicit_arithmetic_types_int8 : enable
#extension GL_EXT_shader_8bit_storage : enable
#extension GL_EXT_shader_explicit_arithmetic_types_int32 : enable
#extension GL_EXT_buffer_reference : enable
#extension GL_EXT_control_flow_attributes : enable

#define M_STEPS   (M_/iM)
#define K_STEPS   (K_/iK)
#define N_STEPS   (N_/iN)
#define K_STEPS_L1 (K_L1/iK)

// Hybrid conv1 (3x3 on the first N_IN hidden channels)
#define K_HYBRID_RAW (N_IN * 9)   // one 3x3 patch per input channel
#define K_HYBRID     ((K_HYBRID_RAW + iK - 1) / iK * iK)  // iK-aligned feature count
#define K_STEPS_HYBRID (K_HYBRID / iK)                    // number of iK-sized tiles

// Halo geometry for the hybrid 3x3 conv. The tile contains iM pixels in one row.
#define HALO_W       (iM + 2)                       // one-pixel border on both sides
#define HALO_PIXELS  (3 * HALO_W)                   // three rows of halo pixels
#define HALO_BATCHES ((HALO_PIXELS + iM - 1) / iM)  // number of iM-pixel matrix batches
#define CENTER_OFF   (HALO_W + 1)                   // flattened index of tile pixel 0

#define WARP_SIZE (2*iM)

layout(local_size_x = 1, local_size_y = WARP_SIZE, local_size_z = 1) in;

// ============================================================================
// Buffers
// ============================================================================
layout(std430, set = 0, binding = 0) buffer buf_matrix_b {
    float16_t matrix_b[LAYERS][K_STEPS][N_STEPS][iK*iN];
};
layout(std430, set = 0, binding = 3) buffer buf_matrix_b_l1 {
    float16_t matrix_b_l1[K_STEPS_L1][N_STEPS][iK*iN];
};
// Jitter components: j[0] is vertical and j[1] is horizontal.
layout(std430, set = 0, binding = 4) buffer buf_j {
    float j[2];
};
// Motion vectors are stored on the LR grid in HR pixel coordinates.
// m[0] is vertical and m[1] is horizontal.
layout(std430, set = 0, binding = 5) buffer buf_m {
    float m[2][IM_H][IM_W];
};
// Previous SR image, sampled from an R8G8B8A8_UNORM image in [0,1].
layout(set = 0, binding = 6) uniform sampler2D sr_prev_image;
// 2H x 2W RGBA8 output buffer. Each u8vec4 stores R, G, B, and A directly.
layout(std430, set = 0, binding = 7) buffer output_image {
    u8vec4 new_buf[2 * IM_H][2 * IM_W];
};
// Current LR render+depth, sampled from an R8G8B8A8_UNORM image and decoded
// from [0,1] back to the network's signed range where consumed.
layout(set = 0, binding = 8) uniform sampler2D x_image;

// Hybrid conv1 weights [K_STEPS_HYBRID][N_STEPS][iK*iN].
// Logical feature order is channel-major: c*9 + ky*3 + kx, with the
// 3x3 kernel taps enumerated row-major. The logical [N_IN*9][N_] matrix
// is stored as row-major iK-by-iN tiles.
layout(set = 0, binding = 9) buffer buf_w_hybrid_conv1 {
    float16_t w_hybrid_conv1[K_STEPS_HYBRID][N_STEPS][iK*iN];
};
// ============================================================================
// Cooperative matrix registers (KHR)
// ============================================================================
coopmat<float, gl_ScopeSubgroup, iM, iN, gl_MatrixUseAccumulator> result[N_STEPS];
coopmat<float16_t, gl_ScopeSubgroup, iM, iK, gl_MatrixUseA> matA[K_STEPS_L1]; // reused for hidden
coopmat<float16_t, gl_ScopeSubgroup, iK, iN, gl_MatrixUseB> matB;

// ============================================================================
// Shared workgroup storage for intermediate matrices and halo features.
// ============================================================================
shared float matCshared_f32[iM*iN];
shared float16_t matCshared_f16[iM*iN];

// im2col input features for one coopmat batch [iM][K_L1]
shared float16_t matA_local[iM][K_L1];

shared float16_t hidden_ext[HALO_BATCHES * iM][N_];

// Hybrid conv1 im2col buffer [iM][K_HYBRID]
shared float16_t hybrid_im2col[iM][K_HYBRID];

// ============================================================================
// Thread/workgroup IDs
// ============================================================================
uint lidy = gl_LocalInvocationID.y;
uint widx = gl_WorkGroupID.x;
uint widy = gl_WorkGroupID.y;

// ============================================================================
// Bilinear sampling
// ============================================================================
vec4 bilinear_sample(sampler2D image, float sample_x, float sample_y) {
    return texture(image, vec2(sample_x + 0.5, sample_y + 0.5));
}

// ============================================================================
// Build one padded input row for one LR pixel:
// LR 3x3x4 + warped HR 4x4x3 + two jitter values.
// ============================================================================
void im2col(int x, int y, uint local_row) {
    const int k1 = 3;  // LR kernel
    const int k2 = 4;  // HR kernel
    int miny = y - (k1-1)/2;
    int maxy = miny + k1;
    int minx = x - (k1-1)/2;
    int maxx = minx + k1;
    int idx = 0;

    // LR frame: x_image, 4 channels, 3x3
    for (int c = 0; c < 4; c++) {
        for (int i = miny; i < maxy; i++) {
            for (int jj = minx; jj < maxx; jj++) {
                bool cond = (i >= 0 && i < IM_H && jj >= 0 && jj < IM_W);
                if (cond) {
                    vec4 x_val = bilinear_sample(x_image, float(jj), float(i));
                    // The RGBA8 input encodes network values in [0,1]; decode
                    // them to the network's expected [-1,1] range.
                    matA_local[local_row][idx] = float16_t(x_val[c] * 2.0 - 1.0);
                } else {
                    matA_local[local_row][idx] = float16_t(0);
                }
                idx++;
            }
        }
    }

    // HR frame: warp the previous SR image using motion vectors on the LR grid,
    // producing the 4x4 high-resolution receptive field.
    miny = 2*y - (k2-1)/2;
    maxy = miny + k2;
    minx = 2*x - (k2-1)/2;
    maxx = minx + k2;
    for (int c = 0; c < 3; c++) {
        for (int i = miny; i < maxy; i++) {
            for (int jj = minx; jj < maxx; jj++) {
                bool cond = (i >= 0 && i < IM_H*2 && jj >= 0 && jj < IM_W*2);
                if (cond) {
                    // Motion vectors are in HR pixel coordinates. The parity
                    // terms select the corresponding HR subpixel (0 or 1).
                    float x_offset = float(jj % 2);
                    float y_offset = float(i % 2);
                    float sample_x = m[1][i / 2][jj / 2] + x_offset;
                    float sample_y = m[0][i / 2][jj / 2] + y_offset;
                    vec4 hr_val = bilinear_sample(sr_prev_image, sample_x, sample_y);
                    float pixel_val = (c == 0) ? hr_val.r : (c == 1) ? hr_val.g : hr_val.b;
                    // Convert the sampled [0,1] value to the network's expected
                    // [-1,1] range.
                    matA_local[local_row][idx] = float16_t(pixel_val * 2.0 - 1.0);
                } else {
                    matA_local[local_row][idx] = float16_t(0);
                }
                idx++;
            }
        }
    }

    // Jitter: 2 scalars
    matA_local[local_row][idx++] = float16_t(j[0]);
    matA_local[local_row][idx++] = float16_t(j[1]);

    // Zero-pad the remaining features to K_L1.
    while (idx < K_L1) {
        matA_local[local_row][idx++] = float16_t(0);
    }
}

// Zero one im2col row (for out-of-image / out-of-halo slots)
void zero_row(uint local_row) {
    for (int i = 0; i < K_L1; i++) {
        matA_local[local_row][i] = float16_t(0);
    }
}

// ============================================================================
// CtoA: convert accumulator (fp32) to A matrix (fp16) via shared memory
// ============================================================================
coopmat<float16_t, gl_ScopeSubgroup, iM, iK, gl_MatrixUseA> CtoA(
    coopmat<float, gl_ScopeSubgroup, iM, iN, gl_MatrixUseAccumulator> matC
) {
    coopmat<float16_t, gl_ScopeSubgroup, iM, iK, gl_MatrixUseA> matA_out;
    barrier();
    coopMatStore(matC, matCshared_f32, 0, iN, gl_CooperativeMatrixLayoutRowMajor);
    barrier();
    const int elems = (iM*iN) / WARP_SIZE;
    float array[elems];
    for (int i = 0; i < elems; i++) {
        array[i] = matCshared_f32[lidy*elems + i];
    }
    barrier();
    for (int i = 0; i < elems; i++) {
        matCshared_f16[lidy*elems + i] = float16_t(array[i]);
    }
    barrier();
    coopMatLoad(matA_out, matCshared_f16, 0, iN, gl_CooperativeMatrixLayoutRowMajor);
    barrier();
    return matA_out;
}

// ============================================================================
// ReLU on A matrix
// ============================================================================
coopmat<float16_t, gl_ScopeSubgroup, iM, iK, gl_MatrixUseA> relu(
    coopmat<float16_t, gl_ScopeSubgroup, iM, iN, gl_MatrixUseA> A
) {
    const int elems = (iM*iN) / WARP_SIZE;
    for (int i = 0; i < elems; i++) {
        A[i] = float16_t(max(A[i], float16_t(0)));
    }
    return A;
}

// ============================================================================
// Residual: skip + ReLU(new)
// ============================================================================
coopmat<float16_t, gl_ScopeSubgroup, iM, iK, gl_MatrixUseA> residual(
    coopmat<float16_t, gl_ScopeSubgroup, iM, iN, gl_MatrixUseA> A_prev,
    coopmat<float16_t, gl_ScopeSubgroup, iM, iK, gl_MatrixUseA> A_new
) {
    const int elems = (iM*iN) / WARP_SIZE;
    for (int i = 0; i < elems; i++) {
        A_prev[i] += float16_t(max(A_new[i], float16_t(0)));
    }
    return A_prev;
}

float sigmoid(float x) {
    return 1.0 / (1.0 + exp(-x));
}

uint8_t encode_output_channel(float value) {
    return uint8_t(round(clamp(value * 0.5 + 0.5, 0.0, 1.0) * 255.0));
}

// ============================================================================
// Hybrid im2col: unfold first N_IN channels of hidden_ext with 3x3 kernel.
// r = local row (0..iM-1) = pixel offset within the tile's strip.
// px, py = the pixel's global coordinates.
// Reads come from the precomputed halo, so vertical AND horizontal neighbours
// are always available. Out-of-image neighbours contribute zero (padding=1).
// ============================================================================
void im2col_hybrid(uint r, int px, int py) {
    int idx = 0;
    for (int c = 0; c < N_IN; c++) {
        for (int ky = -1; ky <= 1; ky++) {
            for (int kx = -1; kx <= 1; kx++) {
                int nx = px + kx;
                int ny = py + ky;
                float16_t v = float16_t(0);
                if (nx >= 0 && nx < IM_W && ny >= 0 && ny < IM_H) {
                    // halo row: hy = ky+1, hx = (nx - (x0-1)) = r + kx + 1
                    uint hidx = uint(ky + 1) * HALO_W + uint(int(r) + kx + 1);
                    v = hidden_ext[hidx][c];
                }
                hybrid_im2col[r][idx] = v;
                idx++;
            }
        }
    }
    // Zero-pad to K_HYBRID (no-op when K_HYBRID_RAW % iK == 0)
    while (idx < K_HYBRID) {
        hybrid_im2col[r][idx++] = float16_t(0);
    }
}

void output_blend() {
    uint tile_idx = widx + widy * uint(IM_W / iM);
    uint pixel_pos = tile_idx * uint(iM) + (lidy / 2);
    if (pixel_pos >= IM_H * IM_W) return;
    if (lidy % 2 == 1) return;
    uint x_base = (pixel_pos % IM_W) * 2;
    uint y_base = (pixel_pos / IM_W) * 2;
    uint row = pixel_pos % iM;

    uint lr_x = pixel_pos % IM_W;
    uint lr_y = pixel_pos / IM_W;
    vec4 x_lr = bilinear_sample(x_image, float(lr_x), float(lr_y));
    x_lr = x_lr * 2.0 - 1.0;

    // Select the jitter quadrant from the signs and blend the current LR
    // pixel into that quadrant with weight 0.25.
    float jy = j[0];
    float jx = j[1];
    uint acc_sx = (jx > 0.0) ? 1u : 0u;
    uint acc_sy = (jy > 0.0) ? 1u : 0u;
    if (row < iN && pixel_pos < IM_H * IM_W) {
        for (uint sy = 0; sy < 2; sy++) {
            for (uint sx = 0; sx < 2; sx++) {
                uint out_x = x_base + sx;
                uint out_y = y_base + sy;
                if (out_x >= 2 * IM_W || out_y >= 2 * IM_H) continue;

                uint sub_idx = sy * 2 + sx;
                float blend_factor = sigmoid(float(matCshared_f16[row * iN + sub_idx]));

                float mv_y = m[0][out_y / 2][out_x / 2];
                float mv_x = m[1][out_y / 2][out_x / 2];

                float x_offset = float(out_x % 2);
                float y_offset = float(out_y % 2);
                float sample_x = mv_x + x_offset;
                float sample_y = mv_y + y_offset;

                bool mv_invalid = (sample_y < 0.0) || (sample_y >= float(2 * IM_H)) ||
                                  (sample_x < 0.0) || (sample_x >= float(2 * IM_W));
                vec4 hr_val = bilinear_sample(sr_prev_image, sample_x, sample_y);

                float bx = (float(out_x) - 0.5) / 2.0 - j[1];
                float by = (float(out_y) - 0.5) / 2.0 - j[0];
                vec4 bil = bilinear_sample(x_image, bx, by);
                bil = bil * 2.0 - 1.0;

                float acc_w = (sx == acc_sx && sy == acc_sy) ? 0.25 : 0.0;
                u8vec4 output_pixel = u8vec4(0, 0, 0, 255);

                for (uint c = 0; c < 3; c++) {
                    float refine = float(matCshared_f16[row * iN + (c + 1) * 4 + sub_idx]);
                    float hr_pixel = (c == 0) ? hr_val.r : (c == 1) ? hr_val.g : hr_val.b;
                    hr_pixel = hr_pixel * 2.0 - 1.0;
                    float blended = blend_factor * (refine + hr_pixel) +
                                    (1.0 - blend_factor) * bil[c];

                    float y = clamp(blended, -1.0, 1.0);

                    y = mv_invalid ? bil[c] : y;

                    float x_pixel = (c == 0) ? x_lr.r : (c == 1) ? x_lr.g : x_lr.b;
                    y = y * (1.0 - acc_w) + x_pixel * acc_w;

                    output_pixel[c] = encode_output_channel(y);
                }
                new_buf[out_y][out_x] = output_pixel;
            }
        }
    }
}

// ============================================================================
// Main
// ============================================================================
void main() {
    uint tile_idx = widx + widy * uint(IM_W / iM);
    uint local_row = lidy / 2;             // 1 matrix row = 2 threads

    // Tile geometry: iM consecutive raster pixels in one image row.
    // The host enforces IM_W % iM == 0; output_blend also guards the final
    // pixel against the image extent.
    uint tile_base = tile_idx * uint(iM);
    uint y0 = tile_base / IM_W;
    uint x0 = tile_base % IM_W;

    // ======== Phase 1+2: layer-0 features for the full 3 x (iM+2) halo ========
    for (uint b = 0; b < HALO_BATCHES; b++) {
        uint h = b * iM + local_row;
        bool valid = false;
        int px = 0, py = 0;
        if (h < HALO_PIXELS) {
            uint hy = h / HALO_W;
            uint hx = h % HALO_W;
            px = int(x0) - 1 + int(hx);
            py = int(y0) - 1 + int(hy);
            valid = (px >= 0 && px < IM_W && py >= 0 && py < IM_H);
        }
        if (valid) {
            im2col(px, py, local_row);
        } else {
            zero_row(local_row);
        }
        barrier();

        for (int k = 0; k < K_STEPS_L1; k++) {
            coopMatLoad(matA[k], matA_local[0], k*iK, K_L1, gl_CooperativeMatrixLayoutRowMajor);
        }
        for (int n = 0; n < N_STEPS; n++) {
            result[n] = coopmat<float, gl_ScopeSubgroup, iM, iN, gl_MatrixUseAccumulator>(0.0);
            for (int k = 0; k < K_STEPS_L1; k++) {
                coopMatLoad(matB, matrix_b_l1[k][n], 0, iN, gl_CooperativeMatrixLayoutRowMajor);
                result[n] = coopMatMulAdd(matA[k], matB, result[n]);
            }
        }
        for (int n = 0; n < N_STEPS; n++) {
            coopmat<float16_t, gl_ScopeSubgroup, iM, iK, gl_MatrixUseA> hA = relu(CtoA(result[n]));
            coopMatStore(hA, hidden_ext[0], b*iM*N_ + n*iN, N_, gl_CooperativeMatrixLayoutRowMajor);
        }
        barrier();
    }

    // ======== Phase 3: Hybrid block ========
    im2col_hybrid(local_row, int(x0) + int(local_row), int(y0));
    barrier();

    for (int n = 0; n < N_STEPS; n++) {
        result[n] = coopmat<float, gl_ScopeSubgroup, iM, iN, gl_MatrixUseAccumulator>(0.0);
    }

    // conv1: hybrid_im2col [iM][K_HYBRID] x w_hybrid_conv1 -> result
    for (int n = 0; n < N_STEPS; n++) {
        for (int k = 0; k < K_STEPS_HYBRID; k++) {
            coopmat<float16_t, gl_ScopeSubgroup, iM, iK, gl_MatrixUseA> matA_tile;
            coopMatLoad(matA_tile, hybrid_im2col[0], k*iK, K_HYBRID, gl_CooperativeMatrixLayoutRowMajor);
            coopMatLoad(matB, w_hybrid_conv1[k][n], 0, iN, gl_CooperativeMatrixLayoutRowMajor);
            result[n] = coopMatMulAdd(matA_tile, matB, result[n]);
        }
    }

    // Skip connection: load the tile's own hidden rows into matA
    for (int n = 0; n < N_STEPS; n++) {
        coopMatLoad(matA[n], hidden_ext[0], CENTER_OFF*N_ + n*iN, N_, gl_CooperativeMatrixLayoutRowMajor);
    }

    // Hybrid output: skip + ReLU(conv1)
    for (int n = 0; n < N_STEPS; n++) {
        matA[n] = residual(matA[n], CtoA(result[n]));
    }

    // ======== Phase 4: Residual blocks + final layer ========
    // Earlier layers are residual blocks; the final layer writes the real
    // output channels to the first output tile.
    for (int l = 0; l < LAYERS; l++) {
        for (int n = 0; n < N_STEPS; n++) {
            result[n] = coopmat<float, gl_ScopeSubgroup, iM, iN, gl_MatrixUseAccumulator>(0.0);
            for (int k = 0; k < K_STEPS; k++) {
                coopMatLoad(matB, matrix_b[l][k][n], 0, iN, gl_CooperativeMatrixLayoutRowMajor);
                result[n] = coopMatMulAdd(matA[k], matB, result[n]);
            }
            if (l == LAYERS - 1)
                break;  // final layer: only tile n=0 contains real output channels
        }

        for (int n = 0; n < N_STEPS; n++) {
            if (l < LAYERS - 1) {
                // Block: ReLU + skip
                matA[n] = residual(matA[n], CtoA(result[n]));
            } else {
                // Final layer: store to shared and blend into the output image.
                matA[n] = CtoA(result[n]);
                if (n == 0)
                    output_blend();
            }
        }
    }
}
