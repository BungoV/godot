/**************************************************************************/
/*  shader_rd_lazy.cpp                                                    */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/os/os.h"
#include "core/templates/safe_refcount.h"
#include "servers/rendering/renderer_rd/shader_rd.h"

#define ENABLE_SHADER_CACHE 1

static constexpr uint64_t CACHE_HEADER_SIZE = 4 + sizeof(uint32_t) * 2;

static bool _read_cache_header(const Ref<FileAccess> &p_file, uint64_t p_file_length, const char *p_expected_magic, uint32_t p_expected_version, uint32_t &r_third_word) {
	if (p_file_length < CACHE_HEADER_SIZE) {
		return false;
	}

	char header[5] = { 0, 0, 0, 0, 0 };
	if (p_file->get_buffer((uint8_t *)header, 4) != 4 || header != String(p_expected_magic)) {
		return false;
	}
	if (p_file->get_32() != p_expected_version) {
		return false;
	}

	r_third_word = p_file->get_32();
	return true;
}

static bool _read_and_create_cached_variant(const Ref<FileAccess> &p_file, uint32_t p_variant_size, RID p_placeholder, const Vector<RD::PipelineImmutableSampler> &p_immutable_samplers, RID &r_shader) {
	Vector<uint8_t> cached_bytes;
	if (cached_bytes.resize(p_variant_size) != OK) {
		return false;
	}
	if (p_file->get_buffer(cached_bytes.ptrw(), p_variant_size) != p_variant_size) {
		return false;
	}

	RID shader = RD::get_singleton()->shader_create_from_bytecode_with_samplers(cached_bytes, p_placeholder, p_immutable_samplers);
	if (shader.is_null()) {
		return false;
	}

	r_shader = shader;
	return true;
}

static bool _write_single_variant_cache_payload(const Ref<FileAccess> &p_file, const Vector<uint8_t> &p_shader_data, const char *p_magic, uint32_t p_version) {
	bool ok = p_file->store_buffer(reinterpret_cast<const uint8_t *>(p_magic), 4) &&
			p_file->store_32(p_version) &&
			p_file->store_32(uint32_t(p_shader_data.size())) &&
			p_file->store_buffer(p_shader_data.ptr(), p_shader_data.size()) &&
			p_file->get_position() == CACHE_HEADER_SIZE + uint64_t(p_shader_data.size()) &&
			p_file->get_error() == OK;
	p_file->close();
	return ok && p_file->get_error() == OK;
}

void ShaderRD::_initialize_lazy_version(Version *p_version) {
	_initialize_version(p_version);
	p_version->variant_compiled.resize_initialized(variant_defines.size());
	p_version->variant_compiled.fill(false);
	p_version->variant_failed.resize_initialized(variant_defines.size());
	p_version->variant_failed.fill(false);
	for (int i = 0; i < group_enabled.size(); i++) {
		_allocate_placeholders(p_version, i);
	}
	p_version->valid = true;
}

void ShaderRD::_prepare_version(Version *p_version) {
	if (per_variant_lazy) {
		_initialize_lazy_version(p_version);
		return;
	}
	_initialize_version(p_version);
	for (int i = 0; i < group_enabled.size(); i++) {
		if (!group_enabled[i]) {
			_allocate_placeholders(p_version, i);
			continue;
		}
		_compile_version_start(p_version, i);
	}
}

RID ShaderRD::_version_get_lazy_shader(Version *p_version, int p_variant) {
	if (p_version->dirty || !p_version->valid || p_version->variant_compiled.size() <= p_variant) {
		_initialize_lazy_version(p_version);
	}
	if (!p_version->variant_compiled[p_variant]) {
		_compile_single_variant(p_version, p_variant);
	}
	return (p_version->valid && !p_version->variant_failed[p_variant]) ? p_version->variants[p_variant] : RID();
}

String ShaderRD::_get_single_variant_cache_relative_path(Version *p_version, int p_group, int p_variant, const String &p_api_name) const {
	String sha1 = _version_get_sha1(p_version);
	return name.path_join(group_sha256[p_group]).path_join(sha1) + "_v" + itos(p_variant) + "." + p_api_name + ".cache";
}

bool ShaderRD::_try_load_single_variant_cache_file(Version *p_version, int p_variant, const String &p_path) {
	Ref<FileAccess> f = FileAccess::open(p_path, FileAccess::READ);
	if (f.is_null()) {
		return false;
	}

	uint64_t len = f->get_length();
	uint32_t variant_size = 0;
	if (!_read_cache_header(f, len, shader_file_header, cache_file_version, variant_size)) {
		return false;
	}
	if (variant_size == 0 || CACHE_HEADER_SIZE + uint64_t(variant_size) != len) {
		return false;
	}

	RID shader;
	if (!_read_and_create_cached_variant(f, variant_size, p_version->variants[p_variant], immutable_samplers, shader)) {
		return false;
	}

	p_version->variants.write[p_variant] = shader;
	return true;
}

bool ShaderRD::_try_load_single_variant_cache(Version *p_version, int p_variant, const String &p_rel_path) {
	if (shader_cache_user_dir_valid && _try_load_single_variant_cache_file(p_version, p_variant, shader_cache_user_dir.path_join(p_rel_path))) {
		return true;
	}
	if (shader_cache_res_dir_valid && _try_load_single_variant_cache_file(p_version, p_variant, shader_cache_res_dir.path_join(p_rel_path))) {
		return true;
	}
	return false;
}

bool ShaderRD::_try_load_variant_from_group_cache_file(Version *p_version, int p_group, int p_variant, const String &p_path) {
	Ref<FileAccess> gf = FileAccess::open(p_path, FileAccess::READ);
	if (gf.is_null()) {
		return false;
	}

	uint64_t file_length = gf->get_length();
	uint32_t variant_count = 0;
	if (!_read_cache_header(gf, file_length, shader_file_header, cache_file_version, variant_count)) {
		return false;
	}

	const LocalVector<int> &group_variants = group_to_variant_map[p_group];
	if (variant_count != group_variants.size()) {
		return false;
	}

	for (uint32_t i = 0; i < variant_count; i++) {
		int variant_id = group_variants[i];
		uint64_t pos = gf->get_position();
		if (pos > file_length || file_length - pos < sizeof(uint32_t)) {
			return false;
		}
		uint32_t variant_size = gf->get_32();
		pos = gf->get_position();
		if (pos > file_length || uint64_t(variant_size) > file_length - pos) {
			return false;
		}
		if (variant_id != p_variant) {
			gf->seek(pos + uint64_t(variant_size));
			continue;
		}
		if (variant_size == 0) {
			return false;
		}

		RID shader;
		if (!_read_and_create_cached_variant(gf, variant_size, p_version->variants[p_variant], immutable_samplers, shader)) {
			return false;
		}

		p_version->variants.write[p_variant] = shader;
		return true;
	}

	return false;
}

bool ShaderRD::_try_load_variant_from_group_cache(Version *p_version, int p_group, int p_variant, const String &p_api_name) {
	if (shader_cache_user_dir_valid && _try_load_variant_from_group_cache_file(p_version, p_group, p_variant, _get_cache_file_path(p_version, p_group, p_api_name, true))) {
		return true;
	}
	if (shader_cache_res_dir_valid && _try_load_variant_from_group_cache_file(p_version, p_group, p_variant, _get_cache_file_path(p_version, p_group, p_api_name, false))) {
		return true;
	}
	return false;
}

void ShaderRD::_save_single_variant_cache(const String &p_rel_path, const Vector<uint8_t> &p_shader_data) const {
	if (!shader_cache_user_dir_valid || p_rel_path.is_empty() || p_shader_data.is_empty()) {
		return;
	}
	if (uint64_t(p_shader_data.size()) > UINT32_MAX) {
		return;
	}

	String final_path = shader_cache_user_dir.path_join(p_rel_path);
	Ref<DirAccess> da = DirAccess::create_for_path(final_path);
	if (da.is_null()) {
		return;
	}

	static SafeNumeric<uint64_t> tmp_counter;
	uint64_t pid = OS::get_singleton() ? uint64_t(OS::get_singleton()->get_process_id()) : 0;
	String tmp_path = final_path + "." + uitos(pid) + "." + uitos(tmp_counter.postincrement()) + ".tmp";

	bool write_ok = false;
	{
		Ref<FileAccess> f = FileAccess::open(tmp_path, FileAccess::WRITE);
		if (f.is_null()) {
			return;
		}
		write_ok = _write_single_variant_cache_payload(f, p_shader_data, shader_file_header, cache_file_version);
	}

	if (!write_ok || da->rename(tmp_path, final_path) != OK) {
		da->remove(tmp_path);
	}
}

void ShaderRD::_compile_single_variant(Version *p_version, int p_variant) {
	p_version->variant_compiled.write[p_variant] = true;
	if (!variants_enabled[p_variant]) {
		p_version->variant_failed.write[p_variant] = true;
		return;
	}

	int group = variant_to_group[p_variant];

#if ENABLE_SHADER_CACHE
	String rel_path;
	bool cache_available = (shader_cache_user_dir_valid || shader_cache_res_dir_valid) && group >= 0 && (uint32_t)group < group_sha256.size() && !group_sha256[group].is_empty();
	if (cache_available) {
		String api_safe_name = String(RD::get_singleton()->get_device_api_name()).validate_filename().to_lower();
		rel_path = _get_single_variant_cache_relative_path(p_version, group, p_variant, api_safe_name);
		if (_try_load_single_variant_cache(p_version, p_variant, rel_path)) {
			return;
		}
		if (_try_load_variant_from_group_cache(p_version, group, p_variant, api_safe_name)) {
			return;
		}
	}
#endif

	CompileData compile_data;
	compile_data.version = p_version;
	compile_data.group = group;

	Vector<String> variant_stage_sources = _build_variant_stage_sources(p_variant, compile_data);
	Vector<RD::ShaderStageSPIRVData> variant_stages = compile_stages(variant_stage_sources, dynamic_buffers);
	if (unlikely(variant_stages.is_empty())) {
		p_version->variant_failed.write[p_variant] = true;
		return;
	}

	Vector<uint8_t> shader_data = RD::get_singleton()->shader_compile_binary_from_spirv(variant_stages, name + ":" + itos(p_variant));
	if (unlikely(shader_data.is_empty())) {
		p_version->variant_failed.write[p_variant] = true;
		return;
	}

	RID shader = RD::get_singleton()->shader_create_from_bytecode_with_samplers(shader_data, p_version->variants[p_variant], immutable_samplers);
	if (unlikely(shader.is_null())) {
		p_version->variant_failed.write[p_variant] = true;
		return;
	}

	p_version->variants.write[p_variant] = shader;

#if ENABLE_SHADER_CACHE
	_save_single_variant_cache(rel_path, shader_data);
#endif
}
