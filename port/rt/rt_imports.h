#ifndef PORT_RT_IMPORTS_H
#define PORT_RT_IMPORTS_H

/*
 * What translated code uses from the runtime. In a game module (RT_GAME_MODULE) each NAME is a
 * pointer NAME_p, declared with RT_IMP in rt.h or hw.h. rt_module.c fills them in the order of
 * RT_IMPORTS, and module.c makes the program's list in the same order.
 *
 * To add a name: mark its declaration RT_IMP, add it here and increase RT_MODULE_ABI.
 */
#define RT_IMPORTS(X) \
    X(bus7_rd16) \
    X(bus7_rd32) \
    X(bus7_rd8) \
    X(bus7_wr16) \
    X(bus7_wr32) \
    X(bus7_wr8) \
    X(bus9_rd16) \
    X(bus9_rd32) \
    X(bus9_rd8) \
    X(bus9_wr16) \
    X(bus9_wr32) \
    X(bus9_wr8) \
    X(hw_main_ram) \
    X(rt_arm7_wram) \
    X(rt_call) \
    X(rt_call_entry) \
    X(rt_call_site) \
    X(rt_check_irq) \
    X(rt_context_jump) \
    X(rt_dtcm) \
    X(rt_dtcm_base) \
    X(rt_fatal) \
    X(rt_fx_atan2_idx) \
    X(rt_fx_div) \
    X(rt_get_cpsr) \
    X(rt_get_spsr) \
    X(rt_glyph_draw) \
    X(rt_gx_port_hit) \
    X(rt_gx_port_miss) \
    X(rt_gx_send32) \
    X(rt_gx_send_mtx43) \
    X(rt_is_entry) \
    X(rt_ldm7) \
    X(rt_ldm9) \
    X(rt_map_scale) \
    X(rt_map_to_screen) \
    X(rt_mcr) \
    X(rt_mem_copy16) \
    X(rt_mem_copy32) \
    X(rt_mem_copy8) \
    X(rt_mem_fill16) \
    X(rt_mem_fill32) \
    X(rt_missing_code) \
    X(rt_mrc) \
    X(rt_native_g3d_geop) \
    X(rt_native_g3d_sbc) \
    X(rt_native_lookat) \
    X(rt_oam_send) \
    X(rt_quad_draw) \
    X(rt_restore_cpsr) \
    X(rt_service) \
    X(rt_set_cpsr) \
    X(rt_set_spsr) \
    X(rt_set_user_reg) \
    X(rt_span7) \
    X(rt_span9) \
    X(rt_stm7) \
    X(rt_stm9) \
    X(rt_swi) \
    X(rt_tex_bind) \
    X(rt_trace) \
    X(rt_trace_on) \
    X(rt_tv_hook) \
    X(rt_tv_on) \
    X(rt_tv_patch) \
    X(rt_undefined) \
    X(rt_unwind) \
    X(rt_user_bank_load_begin) \
    X(rt_user_reg) \
    X(rt_vec_dist_xy) \
    X(rt_vec_dist_xz)

#ifdef RT_GAME_MODULE
#define bus7_rd16 (*bus7_rd16_p)
#define bus7_rd32 (*bus7_rd32_p)
#define bus7_rd8 (*bus7_rd8_p)
#define bus7_wr16 (*bus7_wr16_p)
#define bus7_wr32 (*bus7_wr32_p)
#define bus7_wr8 (*bus7_wr8_p)
#define bus9_rd16 (*bus9_rd16_p)
#define bus9_rd32 (*bus9_rd32_p)
#define bus9_rd8 (*bus9_rd8_p)
#define bus9_wr16 (*bus9_wr16_p)
#define bus9_wr32 (*bus9_wr32_p)
#define bus9_wr8 (*bus9_wr8_p)
#define hw_main_ram (*hw_main_ram_p)
#define rt_arm7_wram (*rt_arm7_wram_p)
#define rt_call (*rt_call_p)
#define rt_call_entry (*rt_call_entry_p)
#define rt_call_site (*rt_call_site_p)
#define rt_check_irq (*rt_check_irq_p)
#define rt_context_jump (*rt_context_jump_p)
#define rt_dtcm (*rt_dtcm_p)
#define rt_dtcm_base (*rt_dtcm_base_p)
#define rt_fatal (*rt_fatal_p)
#define rt_fx_atan2_idx (*rt_fx_atan2_idx_p)
#define rt_fx_div (*rt_fx_div_p)
#define rt_get_cpsr (*rt_get_cpsr_p)
#define rt_get_spsr (*rt_get_spsr_p)
#define rt_glyph_draw (*rt_glyph_draw_p)
#define rt_gx_port_hit (*rt_gx_port_hit_p)
#define rt_gx_port_miss (*rt_gx_port_miss_p)
#define rt_gx_send32 (*rt_gx_send32_p)
#define rt_gx_send_mtx43 (*rt_gx_send_mtx43_p)
#define rt_is_entry (*rt_is_entry_p)
#define rt_ldm7 (*rt_ldm7_p)
#define rt_ldm9 (*rt_ldm9_p)
#define rt_map_scale (*rt_map_scale_p)
#define rt_map_to_screen (*rt_map_to_screen_p)
#define rt_mcr (*rt_mcr_p)
#define rt_mem_copy16 (*rt_mem_copy16_p)
#define rt_mem_copy32 (*rt_mem_copy32_p)
#define rt_mem_copy8 (*rt_mem_copy8_p)
#define rt_mem_fill16 (*rt_mem_fill16_p)
#define rt_mem_fill32 (*rt_mem_fill32_p)
#define rt_missing_code (*rt_missing_code_p)
#define rt_mrc (*rt_mrc_p)
#define rt_native_g3d_geop (*rt_native_g3d_geop_p)
#define rt_native_g3d_sbc (*rt_native_g3d_sbc_p)
#define rt_native_lookat (*rt_native_lookat_p)
#define rt_oam_send (*rt_oam_send_p)
#define rt_quad_draw (*rt_quad_draw_p)
#define rt_restore_cpsr (*rt_restore_cpsr_p)
#define rt_service (*rt_service_p)
#define rt_set_cpsr (*rt_set_cpsr_p)
#define rt_set_spsr (*rt_set_spsr_p)
#define rt_set_user_reg (*rt_set_user_reg_p)
#define rt_span7 (*rt_span7_p)
#define rt_span9 (*rt_span9_p)
#define rt_stm7 (*rt_stm7_p)
#define rt_stm9 (*rt_stm9_p)
#define rt_swi (*rt_swi_p)
#define rt_tex_bind (*rt_tex_bind_p)
#define rt_trace (*rt_trace_p)
#define rt_trace_on (*rt_trace_on_p)
#define rt_tv_hook (*rt_tv_hook_p)
#define rt_tv_on (*rt_tv_on_p)
#define rt_tv_patch (*rt_tv_patch_p)
#define rt_undefined (*rt_undefined_p)
#define rt_unwind (*rt_unwind_p)
#define rt_user_bank_load_begin (*rt_user_bank_load_begin_p)
#define rt_user_reg (*rt_user_reg_p)
#define rt_vec_dist_xy (*rt_vec_dist_xy_p)
#define rt_vec_dist_xz (*rt_vec_dist_xz_p)
#endif

#endif /* PORT_RT_IMPORTS_H */
