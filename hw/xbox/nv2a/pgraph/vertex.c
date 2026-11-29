/*
 * QEMU Geforce NV2A implementation
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2015 Jannik Vogel
 * Copyright (c) 2018-2024 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "hw/xbox/nv2a/nv2a_int.h"
#include "nv2a_vsh_emulator.h"
#include "nv2a_vsh_disassembler.h"

void pgraph_update_inline_value(VertexAttribute *attr, const uint8_t *data)
{
    assert(attr->count <= 4);
    attr->inline_value[0] = 0.0f;
    attr->inline_value[1] = 0.0f;
    attr->inline_value[2] = 0.0f;
    attr->inline_value[3] = 1.0f;

    switch (attr->format) {
        case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_UB_D3D:
        case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_UB_OGL:
            for (uint32_t i = 0; i < attr->count; ++i) {
                attr->inline_value[i] = (float)data[i] / 255.0f;
            }
            break;
        case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_S1: {
            const int16_t *val = (const int16_t *) data;
            for (uint32_t i = 0; i < attr->count; ++i, ++val) {
                attr->inline_value[i] = MAX(-1.0f, (float) *val / 32767.0f);
            }
            break;
        }
        case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_F:
            memcpy(attr->inline_value, data, attr->size * attr->count);
            break;
        case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_S32K: {
            const int16_t *val = (const int16_t *) data;
            for (uint32_t i = 0; i < attr->count; ++i, ++val) {
                attr->inline_value[i] = (float)*val;
            }
            break;
        }
        case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_CMP: {
            /* 3 signed, normalized components packed in 32-bits. (11,11,10) */
            const int32_t val = *(const int32_t *)data;
            int32_t x = val & 0x7FF;
            if (x & 0x400) {
                x |= 0xFFFFF800;
            }
            int32_t y = (val >> 11) & 0x7FF;
            if (y & 0x400) {
                y |= 0xFFFFF800;
            }
            int32_t z = (val >> 22) & 0x7FF;
            if (z & 0x200) {
                z |= 0xFFFFFC00;
            }

            attr->inline_value[0] = MAX(-1.0f, (float)x / 1023.0f);
            attr->inline_value[1] = MAX(-1.0f, (float)y / 1023.0f);
            attr->inline_value[2] = MAX(-1.0f, (float)z / 511.0f);
            break;
        }
    default:
        fprintf(stderr, "Unknown vertex attribute type: for format 0x%x\n",
                attr->format);
        assert(!"Unsupported attribute type");
        break;
    }
}

void pgraph_get_inline_values(PGRAPHState *pg, uint16_t attrs,
                               float values[NV2A_VERTEXSHADER_ATTRIBUTES][4],
                               int *count)
{
    int num_attributes = 0;

    for (int i = 0; i < NV2A_VERTEXSHADER_ATTRIBUTES; i++) {
        if (attrs & (1 << i)) {
            memcpy(values[num_attributes],
                   pg->vertex_attributes[i].inline_value, 4 * sizeof(float));
            num_attributes += 1;
        }
    }

    if (count) {
        *count = num_attributes;
    }
}


void pgraph_allocate_inline_buffer_vertices(PGRAPHState *pg, unsigned int attr)
{
    VertexAttribute *attribute = &pg->vertex_attributes[attr];

    if (attribute->inline_buffer_populated || pg->inline_buffer_length == 0) {
        return;
    }

    /* Now upload the previous attribute value */
    attribute->inline_buffer_populated = true;
    for (int i = 0; i < pg->inline_buffer_length; i++) {
        memcpy(&attribute->inline_buffer[i * 4], attribute->inline_value,
               sizeof(float) * 4);
    }
}

void pgraph_finish_inline_buffer_vertex(PGRAPHState *pg)
{
    pgraph_check_within_begin_end_block(pg);
    assert(pg->inline_buffer_length < NV2A_MAX_BATCH_LENGTH);

    for (int i = 0; i < NV2A_VERTEXSHADER_ATTRIBUTES; i++) {
        VertexAttribute *attribute = &pg->vertex_attributes[i];
        if (attribute->inline_buffer_populated) {
            memcpy(&attribute->inline_buffer[pg->inline_buffer_length * 4],
                   attribute->inline_value, sizeof(float) * 4);
        }
    }

    pg->inline_buffer_length++;
}

void pgraph_reset_inline_buffers(PGRAPHState *pg)
{
    pg->inline_elements_length = 0;
    pg->inline_array_length = 0;
    pg->inline_buffer_length = 0;
    pgraph_reset_draw_arrays(pg);
}

void pgraph_reset_draw_arrays(PGRAPHState *pg)
{
    pg->draw_arrays_length = 0;
    pg->draw_arrays_min_start = -1;
    pg->draw_arrays_max_count = 0;
    pg->draw_arrays_prevent_connect = false;
}

/*
 * Fog carryover only needs the final oFog value, so each cached program is
 * reduced to the steps that can affect it. A backwards liveness pass over
 * register components decides which MAC/ILU operations to keep; the rest are
 * dropped. If oFog is never written, there is nothing to execute at all.
 */
struct VshCarryProgram {
    Nv2aVshProgram program; /* fog slice; steps == NULL if oFog is unwritten */
    bool all_context;       /* a relative read may touch any constant */
    uint8_t num_context;
    uint8_t context[NV2A_VERTEXSHADER_CONSTANTS]; /* constants read */
};

#define VSH_CARRY_NUM_TEMPS 12
#define VSH_CARRY_NUM_OUTPUTS 13
#define VSH_CARRY_R12 12 /* reading r12 reads oPos */

/* Live components per register, bit n = component n (x = bit 0) */
typedef struct VshCarryLiveness {
    uint8_t temp[VSH_CARRY_NUM_TEMPS];
    uint8_t out[VSH_CARRY_NUM_OUTPUTS];
    uint8_t context[NV2A_VERTEXSHADER_CONSTANTS];
    uint8_t address;
    bool all_context;
} VshCarryLiveness;

static uint8_t vsh_carry_written_components(const Nv2aVshOutput *out)
{
    uint8_t c = ((out->writemask & NV2AWM_X) ? 1 : 0) |
                ((out->writemask & NV2AWM_Y) ? 2 : 0) |
                ((out->writemask & NV2AWM_Z) ? 4 : 0) |
                ((out->writemask & NV2AWM_W) ? 8 : 0);

    /* A masked oFog write without x still sets x (see apply_fog_writemask) */
    if (out->type == NV2ART_OUTPUT && out->index == NV2AOR_FOG_COORD && c) {
        c |= 1;
    }
    return c;
}

static uint8_t *vsh_carry_live_slot(VshCarryLiveness *l,
                                    const Nv2aVshOutput *out)
{
    switch (out->type) {
    case NV2ART_TEMPORARY:
        return out->index < VSH_CARRY_NUM_TEMPS ? &l->temp[out->index] : NULL;
    case NV2ART_OUTPUT:
        return out->index < VSH_CARRY_NUM_OUTPUTS ? &l->out[out->index] : NULL;
    case NV2ART_CONTEXT:
        return out->index < NV2A_VERTEXSHADER_CONSTANTS ?
                   &l->context[out->index] : NULL;
    case NV2ART_ADDRESS:
        return &l->address;
    default:
        return NULL;
    }
}

static bool vsh_carry_op_needed(VshCarryLiveness *l,
                                const Nv2aVshOperation *op)
{
    if (op->opcode == NV2AOP_NOP) {
        return false;
    }
    for (int i = 0; i < ARRAY_SIZE(op->outputs); i++) {
        const Nv2aVshOutput *out = &op->outputs[i];
        uint8_t written = vsh_carry_written_components(out);
        if (!written) {
            continue;
        }
        if (out->type == NV2ART_CONTEXT && l->all_context) {
            return true;
        }
        uint8_t *slot = vsh_carry_live_slot(l, out);
        if (slot && (*slot & written)) {
            return true;
        }
    }
    return false;
}

static void vsh_carry_op_kill(VshCarryLiveness *l, const Nv2aVshOperation *op)
{
    for (int i = 0; i < ARRAY_SIZE(op->outputs); i++) {
        const Nv2aVshOutput *out = &op->outputs[i];
        if (out->type == NV2ART_CONTEXT && l->all_context) {
            continue; /* individual constants can't be tracked any more */
        }
        uint8_t *slot = vsh_carry_live_slot(l, out);
        if (slot) {
            *slot &= ~vsh_carry_written_components(out);
        }
    }
}

static void vsh_carry_mark_input(VshCarryLiveness *l, const Nv2aVshInput *in)
{
    uint8_t read = 0;
    for (int i = 0; i < 4; i++) {
        read |= 1 << (in->swizzle[i] & 3);
    }

    switch (in->type) {
    case NV2ART_TEMPORARY:
        if (in->index == VSH_CARRY_R12) {
            l->out[NV2AOR_POS] |= read;
        } else if (in->index < VSH_CARRY_NUM_TEMPS) {
            l->temp[in->index] |= read;
        }
        break;
    case NV2ART_CONTEXT:
        if (in->is_relative) {
            l->all_context = true;
            l->address |= 1;
        } else if (in->index < NV2A_VERTEXSHADER_CONSTANTS) {
            l->context[in->index] |= read;
        }
        break;
    default:
        break; /* inputs are always provided in full */
    }
}

static void vsh_carry_mark_reads(VshCarryLiveness *l,
                                 const Nv2aVshOperation *op, bool is_ilu)
{
    /* Mirrors prepare_inputs(): ILU reads one input, MAC up to three */
    int count = is_ilu ? 1 : ARRAY_SIZE(op->inputs);
    for (int i = 0; i < count; i++) {
        if (op->inputs[i].type == NV2ART_NONE) {
            break;
        }
        vsh_carry_mark_input(l, &op->inputs[i]);
    }
}

static VshCarryProgram *vsh_carry_build(const Nv2aVshProgram *full)
{
    int num_steps = 1;
    while (!full->steps[num_steps - 1].is_final) {
        num_steps++;
    }

    bool *keep_mac = g_new0(bool, num_steps);
    bool *keep_ilu = g_new0(bool, num_steps);
    VshCarryLiveness live = { 0 };
    live.out[NV2AOR_FOG_COORD] = 0xf;

    int kept = 0;
    for (int i = num_steps - 1; i >= 0; i--) {
        const Nv2aVshStep *step = &full->steps[i];

        /* Both operations read their inputs before either one writes */
        keep_mac[i] = vsh_carry_op_needed(&live, &step->mac);
        keep_ilu[i] = vsh_carry_op_needed(&live, &step->ilu);
        if (keep_mac[i]) {
            vsh_carry_op_kill(&live, &step->mac);
        }
        if (keep_ilu[i]) {
            vsh_carry_op_kill(&live, &step->ilu);
        }
        if (keep_mac[i]) {
            vsh_carry_mark_reads(&live, &step->mac, false);
        }
        if (keep_ilu[i]) {
            vsh_carry_mark_reads(&live, &step->ilu, true);
        }
        if (keep_mac[i] || keep_ilu[i]) {
            kept++;
        }
    }

    VshCarryProgram *cp = g_new0(VshCarryProgram, 1);
    if (kept) {
        Nv2aVshStep *out = g_new(Nv2aVshStep, kept);
        int n = 0;
        for (int i = 0; i < num_steps; i++) {
            if (!keep_mac[i] && !keep_ilu[i]) {
                continue;
            }
            out[n] = full->steps[i];
            if (!keep_mac[i]) {
                out[n].mac.opcode = NV2AOP_NOP;
            }
            if (!keep_ilu[i]) {
                out[n].ilu.opcode = NV2AOP_NOP;
            }
            out[n].is_final = (n == kept - 1);
            n++;
        }
        cp->program.steps = out;

        cp->all_context = live.all_context;
        for (int c = 0; !cp->all_context && c < NV2A_VERTEXSHADER_CONSTANTS;
             c++) {
            if (live.context[c]) {
                cp->context[cp->num_context++] = c;
            }
        }
    }

    g_free(keep_mac);
    g_free(keep_ilu);
    return cp;
}

void pgraph_vsh_carryover_invalidate_cache(PGRAPHState *pg)
{
    /* The pending slice is one of the cached programs */
    pgraph_vsh_carryover_resolve(pg);

    for (int i = 0; i < ARRAY_SIZE(pg->vsh_carry_cached_programs); ++i) {
        VshCarryProgram *cp = pg->vsh_carry_cached_programs[i];
        if (cp) {
            g_free(cp->program.steps);
            g_free(cp);
            pg->vsh_carry_cached_programs[i] = NULL;
        }
    }
}

void pgraph_vsh_carryover_discard_pending(PGRAPHState *pg)
{
    pg->vsh_carry_pending = NULL;
}

void pgraph_vsh_carryover_reset(PGRAPHState *pg)
{
    pgraph_vsh_carryover_discard_pending(pg);
    pg->vsh_carry_fog[0] = 0.0f;
    pg->vsh_carry_fog[1] = 0.0f;
    pg->vsh_carry_fog[2] = 0.0f;
    pg->vsh_carry_fog[3] = 1.0f;
    pgraph_vsh_carryover_invalidate_cache(pg);
    pg->vsh_carry_cache_dirty = false;
}

void pgraph_vsh_carryover_update(PGRAPHState *pg)
{
    if (!pg->draw_arrays_length && !pg->inline_elements_length &&
        !pg->inline_buffer_length && !pg->inline_array_length) {
        return;
    }

    if (pg->vsh_carry_cache_dirty) {
        pgraph_vsh_carryover_invalidate_cache(pg);
        pg->vsh_carry_cache_dirty = false;
    }

    bool is_vertex_program = GET_MASK(pgraph_reg_r(pg, NV_PGRAPH_CSV0_D),
                                      NV_PGRAPH_CSV0_D_MODE) == 2;
    if (!is_vertex_program) {
        return;
    }

    uint32_t program_start = GET_MASK(pgraph_reg_r(pg, NV_PGRAPH_CSV0_C),
                                      NV_PGRAPH_CSV0_C_CHEOPS_PROGRAM_START);
    if (program_start >= NV2A_MAX_TRANSFORM_PROGRAM_LENGTH) {
        return;
    }

    VshCarryProgram *cp = pg->vsh_carry_cached_programs[program_start];
    if (!cp) {
        Nv2aVshProgram full = { 0 };
        Nv2aVshParseResult result = nv2a_vsh_parse_program(
            &full, pg->program_data[program_start],
            NV2A_MAX_TRANSFORM_PROGRAM_LENGTH - program_start);
        if (result != NV2AVPR_SUCCESS) {
            return;
        }
        cp = vsh_carry_build(&full);
        nv2a_vsh_program_destroy(&full);
        pg->vsh_carry_cached_programs[program_start] = cp;
    }

    if (!cp->program.steps) {
        return; /* oFog is never written, the carried value is unchanged */
    }

    /*
     * Most draws write oFog and most programs never read the carried value,
     * so only save what the slice reads and run it once something needs the
     * result. Any oFog write sets oFog.x (see apply_fog_writemask), the only
     * component shaders use, so a newer slice supersedes a pending one; the
     * other components of the vector then start from the last resolved value.
     */
    QEMU_BUILD_BUG_MSG(sizeof(pg->vsh_carry_pending_inputs[0]) !=
                           sizeof(pg->vertex_attributes[0].inline_value),
                       "pending inputs and inline values size mismatch");
    QEMU_BUILD_BUG_MSG(ARRAY_SIZE(pg->vsh_carry_pending_inputs) !=
                           ARRAY_SIZE(pg->vertex_attributes),
                       "pending inputs and vertex_attributes size mismatch");
    for (int i = 0; i < ARRAY_SIZE(pg->vertex_attributes); ++i) {
        memcpy(pg->vsh_carry_pending_inputs[i],
               pg->vertex_attributes[i].inline_value,
               sizeof(pg->vsh_carry_pending_inputs[i]));
    }
    if (cp->all_context) {
        memcpy(pg->vsh_carry_pending_context, pg->vsh_constants,
               sizeof(pg->vsh_carry_pending_context));
    } else {
        for (int i = 0; i < cp->num_context; i++) {
            int c = cp->context[i];
            memcpy(pg->vsh_carry_pending_context[c], pg->vsh_constants[c],
                   sizeof(pg->vsh_constants[c]));
        }
    }
    pg->vsh_carry_pending = cp;
}

void pgraph_vsh_carryover_resolve(PGRAPHState *pg)
{
    VshCarryProgram *cp = pg->vsh_carry_pending;
    if (!cp) {
        return;
    }
    pg->vsh_carry_pending = NULL;

    /*
     * Only the registers the slice can read need defined values: inputs and
     * outputs are small enough to set in full, temporaries and a0 start at
     * zero, and only the constants the slice reads are copied.
     */
    Nv2aVshCPUFullExecutionState execution_state;
    memset(execution_state.temp_regs, 0, sizeof(execution_state.temp_regs));
    memset(execution_state.address_reg, 0,
           sizeof(execution_state.address_reg));
    Nv2aVshExecutionState state = {
        execution_state.input_regs, execution_state.output_regs,
        execution_state.temp_regs,  execution_state.context_regs,
        execution_state.address_reg, NULL,
    };

    QEMU_BUILD_BUG_MSG(sizeof(pg->vsh_carry_pending_inputs) !=
                           sizeof(execution_state.input_regs),
                       "input_regs and pending inputs size mismatch");
    memcpy(execution_state.input_regs, pg->vsh_carry_pending_inputs,
           sizeof(execution_state.input_regs));

    for (int i = 0; i < ARRAY_SIZE(execution_state.output_regs) / 4; ++i) {
        execution_state.output_regs[i * 4 + 0] = 0.0f;
        execution_state.output_regs[i * 4 + 1] = 0.0f;
        execution_state.output_regs[i * 4 + 2] = 0.0f;
        execution_state.output_regs[i * 4 + 3] = 1.0f;
    }
    memcpy(&execution_state.output_regs[NV2AOR_FOG_COORD * 4],
           pg->vsh_carry_fog, sizeof(pg->vsh_carry_fog));

    QEMU_BUILD_BUG_MSG(sizeof(execution_state.context_regs) !=
                           sizeof(pg->vsh_carry_pending_context),
                       "context_regs and pending context size mismatch");
    if (cp->all_context) {
        memcpy(execution_state.context_regs, pg->vsh_carry_pending_context,
               sizeof(execution_state.context_regs));
    } else {
        for (int i = 0; i < cp->num_context; i++) {
            int c = cp->context[i];
            memcpy(&execution_state.context_regs[c * 4],
                   pg->vsh_carry_pending_context[c],
                   sizeof(pg->vsh_carry_pending_context[c]));
        }
    }

    nv2a_vsh_emu_execute(&state, &cp->program);

    memcpy(pg->vsh_carry_fog,
           &execution_state.output_regs[NV2AOR_FOG_COORD * 4],
           sizeof(pg->vsh_carry_fog));
}

/*
 * Resolve the carried value if the draw about to be set up may read it, that
 * is unless its vertex program is known to write oFog (then shaders overwrite
 * the carried oFog.x before using it).
 */
void pgraph_vsh_carryover_resolve_for_draw(PGRAPHState *pg)
{
    if (!pg->vsh_carry_pending) {
        return;
    }

    bool is_vertex_program = GET_MASK(pgraph_reg_r(pg, NV_PGRAPH_CSV0_D),
                                      NV_PGRAPH_CSV0_D_MODE) == 2;
    if (!is_vertex_program) {
        return; /* fixed function computes oFog itself */
    }

    uint32_t program_start = GET_MASK(pgraph_reg_r(pg, NV_PGRAPH_CSV0_C),
                                      NV_PGRAPH_CSV0_C_CHEOPS_PROGRAM_START);
    if (!pg->vsh_carry_cache_dirty &&
        program_start < NV2A_MAX_TRANSFORM_PROGRAM_LENGTH) {
        VshCarryProgram *cp = pg->vsh_carry_cached_programs[program_start];
        if (cp && cp->program.steps) {
            return;
        }
    }

    pgraph_vsh_carryover_resolve(pg);
}
