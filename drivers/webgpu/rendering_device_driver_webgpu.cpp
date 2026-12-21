/**************************************************************************/
/*  rendering_device_driver_webgpu.cpp                                    */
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

#ifdef WEBGPU_ENABLED

#include "rendering_device_driver_webgpu.h"

#include "core/crypto/crypto_core.h"
#include "core/io/compression.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/marshalls.h"
#include "core/os/os.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/hashfuncs.h"
#include "core/templates/safe_refcount.h"
#include "core/version.h"
#include "drivers/webgpu/generated/wgsl_cache_identity.gen.h"
#include "drivers/webgpu/pixel_formats_webgpu.h"
#include "drivers/webgpu/rendering_context_driver_webgpu.h"
#include "drivers/webgpu/rendering_shader_container_webgpu.h"
#include "drivers/webgpu/sampled_texture_usage.h"
#include "drivers/webgpu/spirv_preprocess.h"
#include "drivers/webgpu/storage_format_remap.h"
#include "drivers/webgpu/texture_format_conversion.h"
#include "drivers/webgpu/tint_wrapper.h"

#include <thirdparty/misc/smolv.h>

#include <webgpu/webgpu.h>
#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#endif
#include <cstdio> // snprintf; only reached transitively in threaded builds.
#include <cstdlib>
#include <cstring>
#include <vector>

// Define WEBGPU_VERBOSE to enable diagnostic console.log prints in the browser.
// These are disabled by default for production builds.
// #define WEBGPU_VERBOSE

#if defined(WEBGPU_VERBOSE) && defined(__EMSCRIPTEN__)
#define WEBGPU_DIAG(...) EM_ASM(__VA_ARGS__)
#define WEBGPU_DIAG_INT(...) EM_ASM_INT(__VA_ARGS__)
#else
#define WEBGPU_DIAG(...) ((void)0)
#define WEBGPU_DIAG_INT(...) 0
#endif

// Async callbacks can run on Dawn worker threads and can outlive a pipeline
// wrapper that its owner has freed. Keep a process-wide count so the loading
// gate can observe every WebGPU device without retaining a driver pointer.
static SafeNumeric<uint32_t> _pending_async_pipeline_creations;

// Forward declaration for timestamp readback callback (defined below command_timestamp_query_pool_reset).
static void _timestamp_readback_callback(WGPUMapAsyncStatus p_status, WGPUStringView p_message, void *p_userdata1, void *p_userdata2);

// Release everything a pipeline wrapper owns and delete it. Shared between
// pipeline_free and the async-creation callbacks (which own the wrapper's
// destruction when pipeline_free orphaned it mid-flight).
static void _pipeline_wrapper_destroy(WGPipelineWrapper *pw) {
	if (pw->type == WGPipelineWrapper::RENDER && pw->render_handle) {
		wgpuRenderPipelineRelease(pw->render_handle);
		if (pw->render_handle_u16) {
			wgpuRenderPipelineRelease(pw->render_handle_u16);
		}
	} else if (pw->type == WGPipelineWrapper::COMPUTE && pw->compute_handle) {
		wgpuComputePipelineRelease(pw->compute_handle);
	}
	for (int i = 0; i < 6; i++) {
		if (pw->specialized_modules[i]) {
			wgpuShaderModuleRelease(pw->specialized_modules[i]);
		}
	}
	delete pw;
}

// Native Dawn's implicit device synchronization holds the device mutex during
// its last external release while waiting for pipeline workers. A spontaneous
// completion on those workers also needs that mutex, which deadlocks shutdown.
// Deliver native completions through the per-frame event pump instead. Pipeline
// compilation itself remains asynchronous; browser callbacks retain their mode.
#ifdef __EMSCRIPTEN__
static constexpr WGPUCallbackMode PIPELINE_CALLBACK_MODE = WGPUCallbackMode_AllowSpontaneous;
#else
static constexpr WGPUCallbackMode PIPELINE_CALLBACK_MODE = WGPUCallbackMode_AllowProcessEvents;
#endif

// Asynchronous render pipeline creation lands here, once per requested variant
// (a strip pipeline asks for two). The wrapper only becomes usable when every
// variant has arrived.
static void _render_pipeline_async_callback(WGPUCreatePipelineAsyncStatus p_status, WGPURenderPipeline p_pipeline,
		WGPUStringView p_message, void *p_userdata1, void *p_userdata2) {
	WGPipelineWrapper *pw = (WGPipelineWrapper *)p_userdata1;
	if (pw == nullptr) {
		DEV_ASSERT(_pending_async_pipeline_creations.get() > 0);
		_pending_async_pipeline_creations.decrement();
		return;
	}
	bool is_strip_variant = (uintptr_t)p_userdata2 == 1;
	bool destroy_wrapper = false;

	{
		MutexLock lock(pw->mutex);
		if (p_status == WGPUCreatePipelineAsyncStatus_Success && p_pipeline != nullptr) {
			if (is_strip_variant) {
				pw->render_handle_u16 = p_pipeline;
			} else {
				pw->render_handle = p_pipeline;
			}
		} else if (!is_strip_variant) {
			// The Uint16 strip variant is optional; the main pipeline is not.
			pw->failed = true;
			ERR_PRINT(vformat("WebGPU: asynchronous render pipeline creation failed: %s",
					p_message.data ? String::utf8(p_message.data, (int)p_message.length) : String("unknown")));
		}

		if (pw->pending_creations > 0) {
			pw->pending_creations--;
		}
		if (pw->pending_creations == 0) {
			destroy_wrapper = pw->orphaned;
			if (!destroy_wrapper) {
				pw->ready = !pw->failed && pw->render_handle != nullptr;
			}
		}
	}

	// Publish ready/failed before removing this creation from the aggregate.
	// AllowSpontaneous callbacks may run on a Dawn worker thread, so decrementing
	// at callback entry could expose a transient zero while the wrapper still
	// appeared pending to the render thread.
	DEV_ASSERT(_pending_async_pipeline_creations.get() > 0);
	_pending_async_pipeline_creations.decrement();

	if (destroy_wrapper) {
		// pipeline_free ran while creation was in flight. Destroy after releasing
		// the wrapper mutex because destruction deletes the mutex itself.
		_pipeline_wrapper_destroy(pw);
	}
}

// Asynchronous compute pipeline creation. No variants — one callback readies
// (or fails) the wrapper; command_bind_compute_pipeline drops dispatches for
// unready wrappers, so per-frame users (particles, effects) simply pick the
// pipeline up on the first frame after it lands.
static void _compute_pipeline_async_callback(WGPUCreatePipelineAsyncStatus p_status, WGPUComputePipeline p_pipeline,
		WGPUStringView p_message, void *p_userdata1, void *p_userdata2) {
	WGPipelineWrapper *pw = (WGPipelineWrapper *)p_userdata1;
	if (pw == nullptr) {
		DEV_ASSERT(_pending_async_pipeline_creations.get() > 0);
		_pending_async_pipeline_creations.decrement();
		return;
	}
	bool destroy_wrapper = false;

	{
		MutexLock lock(pw->mutex);
		if (p_status == WGPUCreatePipelineAsyncStatus_Success && p_pipeline != nullptr) {
			pw->compute_handle = p_pipeline;
		} else {
			pw->failed = true;
			ERR_PRINT(vformat("WebGPU: asynchronous compute pipeline creation failed: %s",
					p_message.data ? String::utf8(p_message.data, (int)p_message.length) : String("unknown")));
		}

		pw->pending_creations = 0;
		destroy_wrapper = pw->orphaned;
		if (!destroy_wrapper) {
			pw->ready = !pw->failed && pw->compute_handle != nullptr;
		}
	}

	// Keep the aggregate nonzero until ready/failed is visible to readers.
	DEV_ASSERT(_pending_async_pipeline_creations.get() > 0);
	_pending_async_pipeline_creations.decrement();

	if (destroy_wrapper) {
		_pipeline_wrapper_destroy(pw);
	}
}

// Fence work-done callback: fires when wgpuQueueSubmit work completes on GPU.
static void _fence_work_done_callback(WGPUQueueWorkDoneStatus p_status, void *p_userdata1, void *p_userdata2) {
	WGFence *fence = (WGFence *)p_userdata1;
	if (!fence) {
		return;
	}

	DEV_ASSERT(fence->pending_work_done_callbacks > 0);
	fence->pending_work_done_callbacks--;
	if (fence->pending_work_done_callbacks > 0) {
		return;
	}

	// All registered completions have drained; no callback retains this fence.
	if (fence->freed) {
		delete fence;
		return;
	}

	fence->signaled = true;
}

// Older emdawnwebgpu headers omit the message parameter. Overload resolution
// follows the installed callback type, including when the port is overridden.
[[maybe_unused]] static void _fence_work_done_callback(WGPUQueueWorkDoneStatus p_status, WGPUStringView p_message, void *p_userdata1, void *p_userdata2) {
	_fence_work_done_callback(p_status, p_userdata1, p_userdata2);
}

// Parse "@group(G[u]) @binding(B[u])" from a WGSL string.
// Handles the optional 'u'/'i' suffix that Tint emits for integer literals.
// Returns true and sets r_grp/r_bnd on success.
static bool parse_group_binding(const char *p, unsigned int &r_grp, unsigned int &r_bnd) {
	if (strncmp(p, "@group(", 7) != 0) {
		return false;
	}
	const char *g = p + 7;
	char *end = nullptr;
	unsigned long grp = strtoul(g, &end, 10);
	if (end == g) {
		return false;
	}
	if (*end == 'u' || *end == 'i') {
		end++;
	}
	if (*end != ')') {
		return false;
	}
	end++; // skip ')'
	while (*end == ' ') {
		end++;
	}
	if (strncmp(end, "@binding(", 9) != 0) {
		return false;
	}
	const char *b = end + 9;
	unsigned long bnd = strtoul(b, &end, 10);
	if (end == b) {
		return false;
	}
	if (*end == 'u' || *end == 'i') {
		end++;
	}
	if (*end != ')') {
		return false;
	}
	r_grp = (unsigned int)grp;
	r_bnd = (unsigned int)bnd;
	return true;
}

// Finds a literal without reading or scanning beyond p_limit. This is used for
// WGSL declarations, where an unbounded strstr() would repeatedly scan the
// remainder of a large shader before the caller rejected a match past ';'.
static const char *_find_before(const char *p_begin, const char *p_limit, const char *p_needle) {
	const size_t needle_length = strlen(p_needle);
	if (needle_length == 0 || p_begin >= p_limit || (size_t)(p_limit - p_begin) < needle_length) {
		return nullptr;
	}

	const char *p = p_begin;
	const char *last = p_limit - needle_length;
	while (p <= last) {
		p = (const char *)memchr(p, p_needle[0], (size_t)(last - p + 1));
		if (p == nullptr) {
			return nullptr;
		}
		if (memcmp(p, p_needle, needle_length) == 0) {
			return p;
		}
		p++;
	}
	return nullptr;
}

void RenderingDeviceDriverWebGPU::_remap_unsupported_wgsl_storage_formats(char *&r_wgsl) const {
	const std::string remapped = WebGPUStorageFormats::remap_wgsl(r_wgsl, has_texture_formats_tier1, has_texture_formats_tier2);
	if (!remapped.empty()) {
		char *replacement = (char *)malloc(remapped.size() + 1);
		ERR_FAIL_NULL(replacement);
		memcpy(replacement, remapped.c_str(), remapped.size() + 1);
		free(r_wgsl);
		r_wgsl = replacement;
	}
}

// =============================================================================
// SPIR-V → WGSL conversion (Tint + SPIR-V preprocessing)
// =============================================================================
//
// emdawnwebgpu only accepts WGSL, so every shader stage must be converted from
// SPIR-V. Tint (C++, linked directly into the engine WASM) handles the
// conversion. Twelve SPIR-V preprocessing passes (push constant rewriting,
// sampler splitting, Y-flip, etc.) run before Tint's SpirvToWgsl.
//
// Cache lives for process lifetime — the SPIR-V → WGSL mapping is independent
// of the WebGPU device, and a single process never creates more than ~1k
// distinct shaders, so unbounded growth is fine in practice.
// Uses a 64-bit key (two MurmurHash3 passes with different seeds) to avoid
// birthday-paradox collisions that a 32-bit hash would risk at ~1k entries.
struct SpvStageAnalysis {
	HashSet<uint32_t> reachable_binding_keys;
	HashMap<uint32_t, spirv_preprocess::ImageBindingInfo> binding_images;
};

// WebGPU consumes UTF-8. Keeping generated WGSL in String expands its mostly
// ASCII source to UTF-32 and can exhaust the WASM heap during Forward+ warmup.
// Shared by main/local rendering devices. RD instance locks do not protect
// another device or a frame's timed disk flush. Never hold this through Tint,
// SPIR-V analysis or GPU calls; cached pointers only live inside this lock.
static Mutex _wgsl_cache_mutex;
static HashMap<uint64_t, CharString> _spv_to_wgsl_cache;
static HashMap<uint64_t, SpvStageAnalysis> _spv_stage_analysis_cache;
static uint32_t _spv_to_wgsl_cache_hits = 0;
static uint32_t _spv_to_wgsl_cache_misses = 0;
static uint32_t _spv_to_wgsl_precompiled_hits = 0;

static uint64_t _spv_cache_hash(const uint8_t *p_spv_ptr, int p_spv_size) {
	uint32_t hash_lo = hash_murmur3_buffer(p_spv_ptr, p_spv_size);
	uint32_t hash_hi = hash_murmur3_buffer(p_spv_ptr, p_spv_size, 0x9E3779B9);
	return ((uint64_t)hash_hi << 32) | hash_lo;
}

// Build-time precompiled WGSL lookup table (generated by wgsl_precompile.py).
// Sorted by hash for binary search.
#include "drivers/webgpu/wgsl_precompiled.gen.h"

// Binary search the precompiled table for a matching SPIR-V hash.
static const char *_lookup_precompiled_wgsl(uint64_t p_spv_hash) {
	if (_wgsl_precompiled_count == 0 || strcmp(_wgsl_precompiled_fingerprint, WEBGPU_TRANSLATOR_FINGERPRINT) != 0) {
		return nullptr;
	}
	uint32_t lo = 0;
	uint32_t hi = _wgsl_precompiled_count;
	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2;
		if (_wgsl_precompiled[mid].spv_hash < p_spv_hash) {
			lo = mid + 1;
		} else if (_wgsl_precompiled[mid].spv_hash > p_spv_hash) {
			hi = mid;
		} else {
			return _wgsl_precompiled[mid].wgsl;
		}
	}
	return nullptr;
}

// Run SPIR-V preprocessing passes and translate to WGSL via Tint.
// Returns a malloc'd null-terminated WGSL string, or nullptr on failure.
// (set << 16 | binding) for resources the preprocessing passes made unreachable in
// the module translated most recently - the anisotropic samplers it aliases away.
// shader_create_from_container reads this after each stage so the bind group
// layout can stop advertising them to a stage that can no longer reach them.
static LocalVector<uint32_t> _last_unused_binding_keys;

// Count of render pipelines built, so a slow frame can be tied to one.
static uint32_t _pipelines_created_total = 0;

// Collect (group << 16 | binding) of samplers that this WGSL uses to sample a
// depth texture through a non-comparison call. WebGPU only allows comparison or
// non-filtering samplers on depth textures, and Godot reads the shadow atlas
// with an ordinary linear sampler, so those bindings have to be declared - and
// bound - as non-filtering.
// Return the sampler type declared by the shader layout at this binding. Combined
// sampler+texture uniforms store only their texture half as layout_entry, so keep
// checking the separately remembered sampler-half type too.
static WGPUSamplerBindingType _layout_sampler_type(const WGShader *p_shader, uint32_t p_set_index, uint32_t p_binding) {
	if (!p_shader || p_set_index >= (uint32_t)p_shader->bind_group_infos.size()) {
		return WGPUSamplerBindingType_BindingNotUsed;
	}
	for (const WGShader::BindGroupEntry &bge : p_shader->bind_group_infos[p_set_index].entries) {
		if (bge.layout_entry.binding == p_binding &&
				bge.layout_entry.sampler.type != WGPUSamplerBindingType_BindingNotUsed) {
			return bge.layout_entry.sampler.type;
		}
		if (bge.combined_sampler_type != WGPUSamplerBindingType_BindingNotUsed &&
				bge.layout_entry.binding == p_binding + 1) {
			return bge.combined_sampler_type;
		}
	}
	return WGPUSamplerBindingType_BindingNotUsed;
}

static void _collect_depth_paired_samplers(const char *p_wgsl, HashSet<uint32_t> *r_sampler_keys) {
	if (!p_wgsl || !r_sampler_keys) {
		return;
	}

	// Declarations: "@group(G) @binding(B) var NAME : TYPE;"
	HashMap<String, uint32_t> name_to_key;
	HashSet<String> depth_textures;
	{
		const char *p = p_wgsl;
		while ((p = strstr(p, "@group(")) != nullptr) {
			unsigned int grp = 0, bnd = 0;
			if (!parse_group_binding(p, grp, bnd)) {
				p++;
				continue;
			}
			const char *semi = strchr(p, ';');
			const char *var_kw = semi ? _find_before(p, semi, " var") : nullptr;
			if (!var_kw || !semi || var_kw > semi) {
				p = semi ? semi : p + 1;
				continue;
			}
			const char *name_start = var_kw + 4;
			while (name_start < semi && (*name_start == ' ' || *name_start == '<')) {
				// Skip an address space qualifier such as "var<storage, read>".
				if (*name_start == '<') {
					const char *close = strchr(name_start, '>');
					if (!close || close > semi) {
						break;
					}
					name_start = close + 1;
				} else {
					name_start++;
				}
			}
			const char *colon = strchr(name_start, ':');
			if (!colon || colon > semi) {
				p = semi;
				continue;
			}
			const char *name_end = colon;
			while (name_end > name_start && (name_end[-1] == ' ')) {
				name_end--;
			}
			String name = String::utf8(name_start, (int)(name_end - name_start));
			name_to_key.insert(name, ((uint32_t)grp << 16) | (uint32_t)bnd);
			if (_find_before(colon, semi, "texture_depth") != nullptr) {
				depth_textures.insert(name);
			}
			p = semi;
		}
	}

	if (depth_textures.is_empty()) {
		return;
	}

	auto read_ident = [](const char *&c) -> String {
		while (*c && isspace((unsigned char)*c)) {
			c++;
		}
		const char *start = c;
		while (*c && (isalnum((unsigned char)*c) || *c == '_')) {
			c++;
		}
		return String::utf8(start, (int)(c - start));
	};

	// Tint keeps depth textures as typed helper parameters. For example, the
	// directional soft-shadow helper samples `shadow: texture_depth_2d` with
	// the global nearest sampler. Looking only for global texture names misses
	// this use and produces a Filtering layout that WebGPU rejects.
	// Resolve parameter types in their own function: another helper may use
	// the same parameter name for a colour texture with a linear sampler.
	const char *function = p_wgsl;
	while ((function = strstr(function, "fn ")) != nullptr) {
		const char *body = strchr(function, '{');
		if (!body) {
			break;
		}
		const char *body_end = body + 1;
		int braces = 1;
		while (*body_end && braces) {
			if (*body_end == '{') {
				braces++;
			} else if (*body_end == '}') {
				braces--;
			}
			body_end++;
		}

		HashMap<String, bool> depth_parameters;
		const char *parameter = function;
		while (parameter < body && (parameter = (const char *)memchr(parameter, ':', (size_t)(body - parameter))) != nullptr) {
			const char *name_end = parameter;
			while (name_end > function && isspace((unsigned char)name_end[-1])) {
				name_end--;
			}
			const char *name_start = name_end;
			while (name_start > function && (isalnum((unsigned char)name_start[-1]) || name_start[-1] == '_')) {
				name_start--;
			}
			parameter++;
			while (isspace((unsigned char)*parameter)) {
				parameter++;
			}
			depth_parameters.insert(String::utf8(name_start, (int)(name_end - name_start)),
					strncmp(parameter, "texture_depth", 13) == 0);
		}

		// Calls: textureSample*(texture, sampler, ...), excluding comparison
		// forms, which legitimately use a comparison sampler.
		const char *call = body;
		while ((call = _find_before(call, body_end, "textureSample")) != nullptr) {
			const char *open = strchr(call, '(');
			bool is_compare = strncmp(call, "textureSampleCompare", 20) == 0;
			if (!open || open >= body_end || is_compare) {
				call += 13;
				continue;
			}
			const char *arg = open + 1;
			String tex_name = read_ident(arg);
			while (isspace((unsigned char)*arg)) {
				arg++;
			}
			if (*arg != ',') {
				call += 13;
				continue;
			}
			arg++;
			String samp_name = read_ident(arg);
			const bool *parameter_is_depth = depth_parameters.getptr(tex_name);
			bool is_depth = parameter_is_depth ? *parameter_is_depth : depth_textures.has(tex_name);
			if (is_depth && !depth_parameters.has(samp_name)) {
				const uint32_t *key = name_to_key.getptr(samp_name);
				if (key) {
					r_sampler_keys->insert(*key);
				}
			}
			call += 13;
		}
		function = body_end;
	}
}

static char *_translate_spirv_to_wgsl(const uint8_t *p_spv_ptr, int p_spv_size) {
	if (p_spv_size < 20 || (p_spv_size % 4) != 0) {
		return nullptr;
	}

	// Wrap raw bytes in a Vector for the preprocessing API.
	Vector<uint8_t> spv;
	spv.resize(p_spv_size);
	memcpy(spv.ptrw(), p_spv_ptr, p_spv_size);

	// SPIR-V preprocessing (shared with the build-time tint_convert_cli).
	_last_unused_binding_keys.clear();
	Vector<uint32_t> unused_binding_keys;
	spv = spirv_preprocess::run_all(spv, nullptr, &unused_binding_keys);
	for (uint32_t key : unused_binding_keys) {
		_last_unused_binding_keys.push_back(key);
	}

	// Ask before handing it over: Tint aborts the process on constructs it cannot
	// translate, so a shader we know it will choke on has to fail here instead.
	std::string untranslatable = spirv_preprocess::find_untranslatable_construct(spv);
	if (!untranslatable.empty()) {
		ERR_PRINT(vformat("WebGPU: shader uses %s, which cannot be expressed in WGSL.", String::utf8(untranslatable.c_str())));
		return nullptr;
	}

	// Convert to uint32_t words for Tint.
	int word_count = spv.size() / 4;
	std::vector<uint32_t> spirv_words(word_count);
	memcpy(spirv_words.data(), spv.ptr(), spv.size());

	// Call Tint SPIR-V → WGSL via the wrapper (isolates C++20 from Godot's build).
	char *error_msg = nullptr;
	char *out = tint_wrapper_spirv_to_wgsl(spirv_words.data(), spirv_words.size(), &error_msg);
	if (!out) {
		if (error_msg) {
			// Truncate the error message: Tint includes the full SPIR-V disassembly
			// which floods the console. Keep first 1500 chars for diagnostics.
			String err_str = String::utf8(error_msg);
			// Replace newlines with pipes to prevent console splitting.
			err_str = err_str.replace("\n", " | ");
			if (err_str.length() > 1500) {
				err_str = err_str.left(1500) + "... [truncated]";
			}
			ERR_PRINT(vformat("Tint SPIR-V→WGSL failed: %s", err_str));
			free(error_msg);
			// Hand the exact module Tint rejected to the page, so a failure in the
			// browser can be reproduced against the host tint_convert_cli instead of
			// guessed at from a truncated message. Only populated on failure.
			{
#ifdef __EMSCRIPTEN__
				Vector<uint8_t> failed_bytes;
				failed_bytes.resize((int)p_spv_size);
				memcpy(failed_bytes.ptrw(), p_spv_ptr, (size_t)p_spv_size);
				String b64 = CryptoCore::b64_encode_str(failed_bytes.ptr(), failed_bytes.size());
				CharString b64_cs = b64.utf8();
				EM_ASM({
					globalThis['__webgpu_failed_spirv'] = globalThis['__webgpu_failed_spirv'] || [];
					if (globalThis['__webgpu_failed_spirv'].length < 8) {
						globalThis['__webgpu_failed_spirv'].push(UTF8ToString($0));
					} }, b64_cs.get_data());
#endif
			}
		} else {
			ERR_PRINT("Tint SPIR-V→WGSL failed (unknown error)");
		}
		return nullptr;
	}
	return out;
}

// -----------------------------------------------------------------------------
// Persistent WGSL cache. Tint translation of the shader corpus costs ~22 s of
// CPU per boot on wasm (measured, 1400 modules), every visit — the results are
// deterministic per SPIR-V hash, so they are persisted under user:// (IndexedDB
// on web) and preloaded. The file is keyed by the engine version hash: a new
// engine build starts a fresh cache and deletes stale ones.
//
// v4 starts with [u32 magic][u32 version][32-byte translator/profile SHA-256].
// Each record remains [u64 spv_hash][u32 comp_size][u32 raw_size][u32 checksum]
// [zstd bytes]. The payload keeps the v3 WGSL + analysis v1 layout. Source
// identity covers preprocessing, Tint, runtime layout code and target profile,
// including edits made without a new engine commit. Legacy v2/v3 files are
// ignored because they cannot prove translation compatibility.

static constexpr uint32_t WGSL_CACHE_MAGIC = 0x43534757; // "WGSC" in little endian.
static constexpr uint32_t WGSL_CACHE_VERSION = 4;
static constexpr uint32_t WGSL_ANALYSIS_VERSION = 1;
static constexpr uint32_t WGSL_CACHE_MAX_WGSL_SIZE = 16 * 1024 * 1024;
static constexpr uint32_t WGSL_CACHE_MAX_PAYLOAD_SIZE = 32 * 1024 * 1024;
static constexpr uint32_t WGSL_CACHE_MAX_BINDING_COUNT = 64 * 1024;
static constexpr uint32_t WGSL_CACHE_MAX_ENTRY_COUNT = 16 * 1024;
static constexpr uint64_t WGSL_CACHE_MAX_FILE_SIZE = 256 * 1024 * 1024;

static bool _wgsl_disk_cache_loaded = false;
static uint32_t _wgsl_disk_cache_pending = 0;
static uint64_t _wgsl_disk_cache_last_flush_usec = 0;
static HashSet<uint64_t> _wgsl_disk_cache_persisted;

static String _wgsl_disk_cache_dir() {
	return "user://wgsl_cache";
}

static String _wgsl_disk_cache_file() {
	// The format tag is part of the name so that
	// caches written by other builds/formats are purged rather than parsed.
	return _wgsl_disk_cache_dir().path_join(String(GODOT_VERSION_HASH).left(12) + "-" + String(WEBGPU_TRANSLATOR_FINGERPRINT).left(20) + "-v4.bin");
}

static void _wgsl_disk_cache_nuke() {
	Ref<DirAccess> da = DirAccess::create_for_path("user://");
	if (da.is_valid()) {
		da->remove(_wgsl_disk_cache_file());
	}
}

struct WgslCachePendingEntry {
	uint64_t hash = 0;
	CharString wgsl;
	bool has_analysis = false;
	SpvStageAnalysis analysis;
};

static void _wgsl_payload_append_u32(Vector<uint8_t> &r_payload, uint32_t p_value) {
	const int offset = r_payload.size();
	r_payload.resize(offset + 4);
	encode_uint32(p_value, r_payload.ptrw() + offset);
}

static bool _wgsl_payload_read_u32(const Vector<uint8_t> &p_payload, uint32_t &r_offset, uint32_t &r_value) {
	if (r_offset > (uint32_t)p_payload.size() || (uint32_t)p_payload.size() - r_offset < 4) {
		return false;
	}
	r_value = decode_uint32(p_payload.ptr() + r_offset);
	r_offset += 4;
	return true;
}

static bool _wgsl_cache_parse_v3_payload(const Vector<uint8_t> &p_payload, WgslCachePendingEntry &r_entry) {
	uint32_t offset = 0;
	uint32_t wgsl_size = 0;
	if (!_wgsl_payload_read_u32(p_payload, offset, wgsl_size) || wgsl_size == 0 ||
			wgsl_size > WGSL_CACHE_MAX_WGSL_SIZE || wgsl_size > (uint32_t)p_payload.size() - offset) {
		return false;
	}
	const uint8_t *wgsl_bytes = p_payload.ptr() + offset;
	if (memchr(wgsl_bytes, 0, wgsl_size) != nullptr) {
		return false;
	}
	if (r_entry.wgsl.resize_uninitialized(wgsl_size + 1) != OK) {
		return false;
	}
	memcpy(r_entry.wgsl.ptrw(), wgsl_bytes, wgsl_size);
	r_entry.wgsl.ptrw()[wgsl_size] = 0;
	offset += wgsl_size;

	uint32_t analysis_version = 0;
	if (!_wgsl_payload_read_u32(p_payload, offset, analysis_version)) {
		return false;
	}
	if (analysis_version == 0) {
		return offset == (uint32_t)p_payload.size();
	}
	if (analysis_version != WGSL_ANALYSIS_VERSION) {
		return false;
	}

	uint32_t reachable_count = 0;
	if (!_wgsl_payload_read_u32(p_payload, offset, reachable_count) ||
			reachable_count > WGSL_CACHE_MAX_BINDING_COUNT ||
			reachable_count > ((uint32_t)p_payload.size() - offset) / 4) {
		return false;
	}
	for (uint32_t i = 0; i < reachable_count; i++) {
		uint32_t key = 0;
		if (!_wgsl_payload_read_u32(p_payload, offset, key) || r_entry.analysis.reachable_binding_keys.has(key)) {
			return false;
		}
		r_entry.analysis.reachable_binding_keys.insert(key);
	}

	uint32_t image_count = 0;
	if (!_wgsl_payload_read_u32(p_payload, offset, image_count) ||
			image_count > WGSL_CACHE_MAX_BINDING_COUNT ||
			image_count > ((uint32_t)p_payload.size() - offset) / 20) {
		return false;
	}
	for (uint32_t i = 0; i < image_count; i++) {
		uint32_t key = 0;
		spirv_preprocess::ImageBindingInfo info;
		if (!_wgsl_payload_read_u32(p_payload, offset, key) ||
				!_wgsl_payload_read_u32(p_payload, offset, info.dim) ||
				!_wgsl_payload_read_u32(p_payload, offset, info.depth) ||
				!_wgsl_payload_read_u32(p_payload, offset, info.arrayed) ||
				!_wgsl_payload_read_u32(p_payload, offset, info.multisampled) ||
				info.dim > 6 || info.depth > 2 || info.arrayed > 1 || info.multisampled > 1 ||
				r_entry.analysis.binding_images.has(key)) {
			return false;
		}
		r_entry.analysis.binding_images.insert(key, info);
	}

	r_entry.has_analysis = true;
	return offset == (uint32_t)p_payload.size();
}

static bool _wgsl_cache_build_v3_payload(const CharString &p_wgsl, const SpvStageAnalysis *p_analysis, Vector<uint8_t> &r_payload) {
	const uint32_t wgsl_size = (uint32_t)p_wgsl.length();
	if (wgsl_size == 0 || wgsl_size > WGSL_CACHE_MAX_WGSL_SIZE) {
		return false;
	}
	if (p_analysis && (p_analysis->reachable_binding_keys.size() > WGSL_CACHE_MAX_BINDING_COUNT || p_analysis->binding_images.size() > WGSL_CACHE_MAX_BINDING_COUNT)) {
		return false;
	}
	const uint64_t payload_size = 4 + (uint64_t)wgsl_size + 4 +
			(p_analysis ? 4 + (uint64_t)p_analysis->reachable_binding_keys.size() * 4 +
									4 + (uint64_t)p_analysis->binding_images.size() * 20
						: 0);
	if (payload_size > WGSL_CACHE_MAX_PAYLOAD_SIZE) {
		return false;
	}

	r_payload.clear();
	_wgsl_payload_append_u32(r_payload, wgsl_size);
	const int wgsl_offset = r_payload.size();
	r_payload.resize(wgsl_offset + wgsl_size);
	memcpy(r_payload.ptrw() + wgsl_offset, p_wgsl.get_data(), wgsl_size);
	_wgsl_payload_append_u32(r_payload, p_analysis ? WGSL_ANALYSIS_VERSION : 0);
	if (!p_analysis) {
		return true;
	}

	Vector<uint32_t> reachable_keys;
	reachable_keys.resize(p_analysis->reachable_binding_keys.size());
	uint32_t key_index = 0;
	for (uint32_t key : p_analysis->reachable_binding_keys) {
		reachable_keys.write[key_index++] = key;
	}
	reachable_keys.sort();
	_wgsl_payload_append_u32(r_payload, reachable_keys.size());
	for (uint32_t key : reachable_keys) {
		_wgsl_payload_append_u32(r_payload, key);
	}

	Vector<uint32_t> image_keys;
	image_keys.resize(p_analysis->binding_images.size());
	key_index = 0;
	for (const KeyValue<uint32_t, spirv_preprocess::ImageBindingInfo> &kv : p_analysis->binding_images) {
		image_keys.write[key_index++] = kv.key;
	}
	image_keys.sort();
	_wgsl_payload_append_u32(r_payload, image_keys.size());
	for (uint32_t key : image_keys) {
		const spirv_preprocess::ImageBindingInfo *info = p_analysis->binding_images.getptr(key);
		if (!info) {
			return false;
		}
		_wgsl_payload_append_u32(r_payload, key);
		_wgsl_payload_append_u32(r_payload, info->dim);
		_wgsl_payload_append_u32(r_payload, info->depth);
		_wgsl_payload_append_u32(r_payload, info->arrayed);
		_wgsl_payload_append_u32(r_payload, info->multisampled);
	}

	return (uint64_t)r_payload.size() == payload_size;
}

// Parses one cache file; returns entry count, -1 on corruption. A file is
// committed to the process caches only after every record validates.
static int _wgsl_cache_parse_file(const String &p_path) {
	Ref<FileAccess> f = FileAccess::open(p_path, FileAccess::READ);
	if (f.is_null()) {
		return 0;
	}
	const uint64_t len = f->get_length();
	if (len == 0) {
		return 0;
	}
	if (len > WGSL_CACHE_MAX_FILE_SIZE) {
		return -1;
	}

	// Legacy records have no translator identity. They cannot be promoted just
	// because their SPIR-V hash matches: preprocessing and Tint may have changed.
	uint8_t fingerprint[32];
	if (len < 40 || f->get_32() != WGSL_CACHE_MAGIC || f->get_32() != WGSL_CACHE_VERSION ||
			f->get_buffer(fingerprint, sizeof(fingerprint)) != sizeof(fingerprint) ||
			memcmp(fingerprint, WEBGPU_TRANSLATOR_FINGERPRINT_BYTES, sizeof(fingerprint)) != 0) {
		return -2; // Incompatible source/profile identity, not damaged records.
	}

	Vector<uint8_t> comp;
	Vector<uint8_t> raw;
	LocalVector<WgslCachePendingEntry> pending;
	HashSet<uint64_t> pending_hashes;
	while (f->get_position() < len) {
		if (pending.size() >= WGSL_CACHE_MAX_ENTRY_COUNT) {
			return -1;
		}
		if (len - f->get_position() < 20) {
			return -1;
		}
		WgslCachePendingEntry entry;
		entry.hash = f->get_64();
		if (pending_hashes.has(entry.hash)) {
			return -1;
		}
		pending_hashes.insert(entry.hash);
		const uint32_t comp_size = f->get_32();
		const uint32_t raw_size = f->get_32();
		const uint32_t checksum = f->get_32();
		const uint32_t max_raw_size = WGSL_CACHE_MAX_PAYLOAD_SIZE;
		if (comp_size == 0 || raw_size == 0 || raw_size > max_raw_size || comp_size > len - f->get_position()) {
			return -1;
		}
		comp.resize(comp_size);
		if (f->get_buffer(comp.ptrw(), comp_size) != comp_size) {
			return -1;
		}
		if (hash_murmur3_buffer(comp.ptr(), comp_size) != checksum) {
			return -1;
		}
		raw.resize(raw_size);
		int r = Compression::decompress(raw.ptrw(), raw_size, comp.ptr(), comp_size, Compression::MODE_ZSTD);
		if (r != (int)raw_size) {
			return -1;
		}
		if (!_wgsl_cache_parse_v3_payload(raw, entry)) {
			return -1;
		}
		pending.push_back(entry);
	}
	uint32_t inserted = 0;
	for (const WgslCachePendingEntry &entry : pending) {
		// Bundled entries are loaded first. A user cache may fill missing
		// hashes, but must not overwrite the shipped WGSL or its analysis.
		if (_spv_to_wgsl_cache.has(entry.hash)) {
			continue;
		}
		inserted++;
		_spv_to_wgsl_cache[entry.hash] = entry.wgsl;
		if (entry.has_analysis) {
			_spv_stage_analysis_cache[entry.hash] = entry.analysis;
		}
		_wgsl_disk_cache_persisted.insert(entry.hash);
	}
	return inserted;
}

static void _wgsl_disk_cache_load() {
	MutexLock lock(_wgsl_cache_mutex);
	if (_wgsl_disk_cache_loaded) {
		return;
	}
	_wgsl_disk_cache_loaded = true;
	print_line(String("[WGSLCACHE] translator/profile ") + WEBGPU_TRANSLATOR_FINGERPRINT);

	// Deploy-time seed: shipped as a plain HTTP asset and copied into MEMFS by
	// the shell page before start. Lives outside the IndexedDB-persisted mount
	// on purpose - entries it covers are never written to IndexedDB, keeping
	// the boot-time IDBFS restore small. Corruption cannot happen mid-write
	// here (the file is read-only), so a bad seed is just ignored.
	const uint32_t seed_analysis_before = _spv_stage_analysis_cache.size();
	int seeded = 0;
	for (const String &path : { String("/tmp/wgsl_seed.bin"), String("res://.godot/shader_cache/wgsl_seed.bin") }) {
		const int parsed = _wgsl_cache_parse_file(path);
		if (parsed > 0) {
			seeded += parsed;
		} else if (parsed < 0) {
			print_verbose(vformat("[WGSLCACHE] ignored %s bundled cache %s; regenerate with the matching translator/profile", parsed == -2 ? "incompatible" : "corrupt", path));
		}
	}
	if (seeded > 0) {
		print_verbose(vformat("[WGSLCACHE] seeded %d entries from bundled cache (%d with SPIR-V binding metadata)",
				seeded, _spv_stage_analysis_cache.size() - seed_analysis_before));
	}

	Ref<DirAccess> da = DirAccess::create_for_path("user://");
	if (da.is_valid()) {
		da->make_dir_recursive(_wgsl_disk_cache_dir());
		// Purge caches from other engine builds.
		Ref<DirAccess> cd = DirAccess::open(_wgsl_disk_cache_dir());
		if (cd.is_valid()) {
			String current = _wgsl_disk_cache_file().get_file();
			cd->list_dir_begin();
			for (String f = cd->get_next(); !f.is_empty(); f = cd->get_next()) {
				if (!cd->current_is_dir() && f != current) {
					cd->remove(f);
				}
			}
			cd->list_dir_end();
		}
	}

	const uint32_t user_analysis_before = _spv_stage_analysis_cache.size();
	int loaded = _wgsl_cache_parse_file(_wgsl_disk_cache_file());
	if (loaded < 0) {
		// One bad byte poisons unknown shaders (they fail module creation and the
		// scene renders error-magenta) - self-heal by refusing all of it. The next
		// boot repopulates from Tint (or the seed).
		_wgsl_disk_cache_nuke();
		if (loaded == -2) {
			print_verbose("[WGSLCACHE] incompatible translator/profile cache discarded");
		} else {
			WARN_PRINT("[WGSLCACHE] corrupt cache discarded");
		}
		return;
	}
	if (loaded > 0) {
		print_verbose(vformat("[WGSLCACHE] loaded %d entries (%d with SPIR-V binding metadata)",
				loaded, _spv_stage_analysis_cache.size() - user_analysis_before));
	}
}

static void _wgsl_disk_cache_flush(bool p_force = true) {
	MutexLock lock(_wgsl_cache_mutex);
	if (_wgsl_disk_cache_pending == 0 || (!p_force && OS::get_singleton()->get_ticks_usec() - _wgsl_disk_cache_last_flush_usec <= 2000000)) {
		return;
	}
	Ref<FileAccess> f = FileAccess::open(_wgsl_disk_cache_file(), FileAccess::READ_WRITE);
	if (f.is_null()) {
		f = FileAccess::open(_wgsl_disk_cache_file(), FileAccess::WRITE);
	}
	if (f.is_null()) {
		return;
	}
	if (f->get_length() == 0) {
		if (!f->store_32(WGSL_CACHE_MAGIC) || !f->store_32(WGSL_CACHE_VERSION) ||
				!f->store_buffer(WEBGPU_TRANSLATOR_FINGERPRINT_BYTES, sizeof(WEBGPU_TRANSLATOR_FINGERPRINT_BYTES))) {
			return;
		}
	}
	f->seek_end();
	uint32_t written = 0;
	Vector<uint8_t> raw;
	for (const KeyValue<uint64_t, CharString> &kv : _spv_to_wgsl_cache) {
		if (_wgsl_disk_cache_persisted.has(kv.key)) {
			continue;
		}
		const CharString &cs = kv.value;
		const SpvStageAnalysis *analysis = _spv_stage_analysis_cache.getptr(kv.key);
		if (!_wgsl_cache_build_v3_payload(cs, analysis, raw)) {
			continue;
		}
		const int raw_size = raw.size();
		Vector<uint8_t> comp;
		comp.resize(Compression::get_max_compressed_buffer_size(raw_size, Compression::MODE_ZSTD));
		int comp_size = Compression::compress(comp.ptrw(), raw.ptr(), raw_size, Compression::MODE_ZSTD);
		if (comp_size <= 0) {
			continue;
		}
		if (!f->store_64(kv.key) ||
				!f->store_32((uint32_t)comp_size) ||
				!f->store_32((uint32_t)raw_size) ||
				!f->store_32(hash_murmur3_buffer(comp.ptr(), comp_size)) ||
				!f->store_buffer(comp.ptr(), comp_size)) {
			break;
		}
		_wgsl_disk_cache_persisted.insert(kv.key);
		written++;
	}
	f.unref(); // Close: on web this marks user:// for IndexedDB sync.
	_wgsl_disk_cache_pending = 0;
	_wgsl_disk_cache_last_flush_usec = OS::get_singleton()->get_ticks_usec();
	if (written > 0) {
		print_verbose(vformat("[WGSLCACHE] flushed %d new entries (session: cache=%d precompiled=%d tint=%d)",
				written, _spv_to_wgsl_cache_hits, _spv_to_wgsl_precompiled_hits, _spv_to_wgsl_cache_misses));
	}
}

// Older persisted seeds and build-time tables predate Tint's warning directive.
// Apply it while making the module's existing mutable copy, so warm caches get
// the same behavior as fresh translations without invalidating or redoing them.
static char *_copy_wgsl_for_module(const char *p_wgsl, size_t p_length) {
	static constexpr char directive[] = "diagnostic(off, chromium.unreachable_code);\n";
	const size_t prefix_length = _find_before(p_wgsl, p_wgsl + p_length, "diagnostic(off, chromium.unreachable_code)") ? 0 : sizeof(directive) - 1;
	char *out = (char *)malloc(prefix_length + p_length + 1);
	if (!out) {
		return nullptr;
	}
	memcpy(out, directive, prefix_length);
	memcpy(out + prefix_length, p_wgsl, p_length + 1);
	return out;
}

// Returns a malloc'd null-terminated WGSL string (caller must free), or nullptr on
// failure. Checks: (1) in-memory cache, (2) precompiled table, (3) Tint fallback.
static char *_spv_to_wgsl_cached_hashed(const uint8_t *p_spv_ptr, int p_spv_size, uint64_t p_spv_hash) {
	_wgsl_disk_cache_load();
	uint32_t precompiled_hits = 0;
	{
		MutexLock lock(_wgsl_cache_mutex);
		// Copy while protected: another rendering device can grow the map.
		const CharString *cached = _spv_to_wgsl_cache.getptr(p_spv_hash);
		if (cached) {
			_spv_to_wgsl_cache_hits++;
			return _copy_wgsl_for_module(cached->get_data(), (size_t)cached->length());
		}
		const char *precompiled = _lookup_precompiled_wgsl(p_spv_hash);
		if (precompiled) {
			precompiled_hits = ++_spv_to_wgsl_precompiled_hits;
			_spv_to_wgsl_cache[p_spv_hash] = CharString(precompiled);
		} else {
			_spv_to_wgsl_cache_misses++;
		}
	}
	if (precompiled_hits != 0) {
		WEBGPU_DIAG({
			if ($0 <= 5 || ($0 % 50) === 0) {
				console.log('[SHADER] Precompiled WGSL hit #' + $0);
			} }, precompiled_hits);
		const char *precompiled = _lookup_precompiled_wgsl(p_spv_hash);
		return _copy_wgsl_for_module(precompiled, strlen(precompiled));
	}

	// A duplicate concurrent translation is harmless; holding a shared cache
	// lock through Tint or callbacks would serialize unrelated devices.
	char *wgsl_str = _translate_spirv_to_wgsl(p_spv_ptr, p_spv_size);
	bool flush = false;
	[[maybe_unused]] uint32_t cache_hits = 0;
	[[maybe_unused]] uint32_t cache_misses = 0;
	{
		MutexLock lock(_wgsl_cache_mutex);
		if (wgsl_str && !_spv_to_wgsl_cache.has(p_spv_hash)) {
			_spv_to_wgsl_cache[p_spv_hash] = CharString(wgsl_str);
			_wgsl_disk_cache_pending++;
			flush = _wgsl_disk_cache_pending >= 64;
		}
		precompiled_hits = _spv_to_wgsl_precompiled_hits;
		cache_hits = _spv_to_wgsl_cache_hits;
		cache_misses = _spv_to_wgsl_cache_misses;
	}
	if (flush) {
		_wgsl_disk_cache_flush();
	}
	WEBGPU_DIAG({
		if ($2 <= 5 || ($2 % 50) === 0) {
			console.log('[SHADER] WGSL stats: precompiled_hits=' + $0 + ' cache_hits=' + $1 + ' tint_misses=' + $2);
		} }, precompiled_hits, cache_hits, cache_misses);
	return wgsl_str;
}

static char *_spv_to_wgsl_cached(const uint8_t *p_spv_ptr, int p_spv_size) {
	return _spv_to_wgsl_cached_hashed(p_spv_ptr, p_spv_size, _spv_cache_hash(p_spv_ptr, p_spv_size));
}

// =============================================================================
// Storage Texture Format Validation
// =============================================================================

// Returns true if the WebGPU texture format is a depth or depth/stencil format.
static bool _is_depth_format(WGPUTextureFormat p_format) {
	switch (p_format) {
		case WGPUTextureFormat_Depth16Unorm:
		case WGPUTextureFormat_Depth24Plus:
		case WGPUTextureFormat_Depth24PlusStencil8:
		case WGPUTextureFormat_Depth32Float:
		case WGPUTextureFormat_Depth32FloatStencil8:
			return true;
		default:
			return false;
	}
}

// Returns true for 32-bit float formats that require the float32-filterable
// feature for linear sampling (R32Float, RG32Float, RGBA32Float).
static bool _is_float32_format(WGPUTextureFormat p_format) {
	switch (p_format) {
		case WGPUTextureFormat_R32Float:
		case WGPUTextureFormat_RG32Float:
		case WGPUTextureFormat_RGBA32Float:
			return true;
		default:
			return false;
	}
}

// WebGPU supports exactly two sample counts: 1 and 4. Godot's TextureSamples
// enum also offers 2x, 8x, 16x and beyond, and passing any of those straight
// through fails texture creation outright — "The sample count (2) of the texture
// is not supported" — after which every view, attachment and pipeline built from
// that texture is invalid, which reaches the screen as an all-black viewport.
// Anything multisampled therefore lands on 4.
//
// p_samples is Godot's enum, i.e. the base-2 exponent: 0 = TEXTURE_SAMPLES_1.
static uint32_t _wgpu_sample_count(uint32_t p_samples) {
	return p_samples == 0 ? 1u : 4u;
}

// Maps a WGPUTextureFormat to the WGPUTextureSampleType needed for a sampled
// texture BGL entry. Integer formats → Uint/Sint, everything else → UnfilterableFloat.
// Every integer format has to be listed: a missing case falls through to the
// float default and poisons any pipeline whose shader declares texture_2d<i32>.
static WGPUTextureSampleType _texture_sample_type_for_format(WGPUTextureFormat p_format) {
	switch (p_format) {
		case WGPUTextureFormat_R8Uint:
		case WGPUTextureFormat_R16Uint:
		case WGPUTextureFormat_R32Uint:
		case WGPUTextureFormat_RG8Uint:
		case WGPUTextureFormat_RG16Uint:
		case WGPUTextureFormat_RG32Uint:
		case WGPUTextureFormat_RGBA8Uint:
		case WGPUTextureFormat_RGBA16Uint:
		case WGPUTextureFormat_RGBA32Uint:
		case WGPUTextureFormat_RGB10A2Uint:
			return WGPUTextureSampleType_Uint;
		case WGPUTextureFormat_R8Sint:
		case WGPUTextureFormat_R16Sint:
		case WGPUTextureFormat_R32Sint:
		case WGPUTextureFormat_RG8Sint:
		case WGPUTextureFormat_RG16Sint:
		case WGPUTextureFormat_RG32Sint:
		case WGPUTextureFormat_RGBA8Sint:
		case WGPUTextureFormat_RGBA16Sint:
		case WGPUTextureFormat_RGBA32Sint:
			return WGPUTextureSampleType_Sint;
		default:
			return WGPUTextureSampleType_UnfilterableFloat;
	}
}

// Reads the component type out of a WGSL sampled-texture declaration, e.g. the
// "i32" in "texture_2d<i32>". Storage textures (texture_storage_*<format, access>)
// and depth textures (no type parameter) must not be passed here.
// Returns Undefined when there is no parseable type parameter.
static WGPUTextureSampleType _wgsl_declared_sample_type(const char *p_type, const char *p_limit) {
	const char *lt = nullptr;
	for (const char *c = p_type; c < p_limit && *c; c++) {
		if (*c == '<') {
			lt = c + 1;
			break;
		}
	}
	if (!lt) {
		return WGPUTextureSampleType_Undefined;
	}
	while (lt < p_limit && (*lt == ' ' || *lt == '\t')) {
		lt++;
	}
	if (lt + 3 > p_limit) {
		return WGPUTextureSampleType_Undefined;
	}
	if (strncmp(lt, "i32", 3) == 0) {
		return WGPUTextureSampleType_Sint;
	}
	if (strncmp(lt, "u32", 3) == 0) {
		return WGPUTextureSampleType_Uint;
	}
	if (strncmp(lt, "f32", 3) == 0) {
		return WGPUTextureSampleType_Float;
	}
	return WGPUTextureSampleType_Undefined;
}

static WGPUTextureView _create_depth_sample_view(WGTexture *p_texture, WGPUTextureViewDimension p_dimension) {
	WGPUTextureViewDescriptor view = {};
	// Leave the format unspecified so Depth24PlusStencil8 / Depth32FloatStencil8
	// select the compatible depth-only format. Attachment views keep both aspects.
	view.dimension = p_dimension == WGPUTextureViewDimension_Undefined ? p_texture->view_dimension : p_dimension;
	view.aspect = WGPUTextureAspect_DepthOnly;
	view.baseMipLevel = p_texture->base_mipmap;
	view.mipLevelCount = p_texture->mipmaps;
	view.baseArrayLayer = p_texture->base_layer;
	view.arrayLayerCount = view.dimension == WGPUTextureViewDimension_2D ? 1 : p_texture->layers;
	return wgpuTextureCreateView(p_texture->gpu_handle(), &view);
}

// The sample type for a sampled-texture BGL entry. The layout has to describe
// what the shader declared, not what the Godot-side texture format suggests:
// an integer texture described as a float variant fails pipeline creation with
// "shader's texture sample type isn't compatible with the layout's", and every
// later use of that pipeline re-emits the error as cascade noise.
static WGPUTextureSampleType _resolve_texture_sample_type(
		const HashMap<uint32_t, WGPUTextureSampleType> &p_declared,
		uint32_t p_key, bool p_is_depth, bool p_is_ms, bool p_requires_filtering) {
	if (p_is_depth) {
		return WGPUTextureSampleType_Depth;
	}
	if (p_declared.has(p_key)) {
		const WGPUTextureSampleType declared = p_declared[p_key];
		// Integer textures are never filterable, and the MSAA rule below does
		// not apply to them - Sint/Uint are already the only legal choice.
		if (declared == WGPUTextureSampleType_Sint || declared == WGPUTextureSampleType_Uint) {
			return declared;
		}
	}
	// Exact fetches and dimensions also accept unfilterable float32 textures.
	// Filtering image operations keep the stricter Float contract.
	return (p_is_ms || !p_requires_filtering) ? WGPUTextureSampleType_UnfilterableFloat : WGPUTextureSampleType_Float;
}

// Sample type for a storage texture that the preprocessor rewrote into a sampled
// one. The declared WGSL component type wins for integer textures; for float ones
// the storage format is the better source, because it also distinguishes the
// unfilterable 32-bit float formats that a bare "f32" in WGSL does not.
static WGPUTextureSampleType _resolve_storage_sampled_type(
		const HashMap<uint32_t, WGPUTextureSampleType> &p_declared,
		uint32_t p_key, WGPUTextureFormat p_format) {
	if (p_declared.has(p_key)) {
		const WGPUTextureSampleType declared = p_declared[p_key];
		if (declared == WGPUTextureSampleType_Sint || declared == WGPUTextureSampleType_Uint) {
			return declared;
		}
	}
	return _texture_sample_type_for_format(p_format);
}

// Maps a WGSL storage-texture format enumerant ("rgba8unorm", "rgb10a2unorm", ...)
// to its WGPUTextureFormat. p_name points at the first character of the name inside
// the type parameter list; the name ends at the first ',', '>' or space.
//
// Returns Undefined for an unrecognized name, so callers can warn rather than
// silently substitute a format the shader never declared: a wrong format here
// fails pipeline creation with "the layout's binding format (X) doesn't match the
// shader's binding format (Y)", and the poisoned pipeline then re-emits a
// validation error on every frame that binds it.
// Image-format fallback for declarations eliminated by constant folding. These
// numeric values are the SPIR-V ImageFormat enumeration, not Godot DataFormat.
static WGPUTextureFormat _spirv_storage_format(uint32_t p_format) {
	switch (p_format) {
		case 1:
			return WGPUTextureFormat_RGBA32Float;
		case 2:
			return WGPUTextureFormat_RGBA16Float;
		case 3:
			return WGPUTextureFormat_R32Float;
		case 4:
			return WGPUTextureFormat_RGBA8Unorm;
		case 5:
			return WGPUTextureFormat_RGBA8Snorm;
		case 6:
			return WGPUTextureFormat_RG32Float;
		case 7:
			return WGPUTextureFormat_RG16Float;
		case 8:
			return WGPUTextureFormat_RG11B10Ufloat;
		case 9:
			return WGPUTextureFormat_R16Float;
		// Match the normalized-16 shader lowering. Resource allocation must use
		// an actual floating-point fallback (as Canvas SDF does), never reinterpret
		// normalized input bytes as floats.
		case 10:
			return WGPUTextureFormat_RGBA16Float;
		case 12:
			return WGPUTextureFormat_RG16Float;
		case 14:
			return WGPUTextureFormat_R16Float;
		case 16:
			return WGPUTextureFormat_RGBA16Float;
		case 17:
			return WGPUTextureFormat_RG16Float;
		case 19:
			return WGPUTextureFormat_R16Float;
		case 11:
			return WGPUTextureFormat_RGB10A2Unorm;
		case 13:
			return WGPUTextureFormat_RG8Unorm;
		case 15:
			return WGPUTextureFormat_R8Unorm;
		case 18:
			return WGPUTextureFormat_RG8Snorm;
		case 20:
			return WGPUTextureFormat_R8Snorm;
		case 21:
			return WGPUTextureFormat_RGBA32Sint;
		case 22:
			return WGPUTextureFormat_RGBA16Sint;
		case 23:
			return WGPUTextureFormat_RGBA8Sint;
		case 24:
			return WGPUTextureFormat_R32Sint;
		case 25:
			return WGPUTextureFormat_RG32Sint;
		case 26:
			return WGPUTextureFormat_RG16Sint;
		case 27:
			return WGPUTextureFormat_RG8Sint;
		case 28:
			return WGPUTextureFormat_R16Sint;
		case 29:
			return WGPUTextureFormat_R8Sint;
		case 30:
			return WGPUTextureFormat_RGBA32Uint;
		case 31:
			return WGPUTextureFormat_RGBA16Uint;
		case 32:
			return WGPUTextureFormat_RGBA8Uint;
		case 33:
			return WGPUTextureFormat_R32Uint;
		case 34:
			return WGPUTextureFormat_RGB10A2Uint;
		case 35:
			return WGPUTextureFormat_RG32Uint;
		case 36:
			return WGPUTextureFormat_RG16Uint;
		case 37:
			return WGPUTextureFormat_RG8Uint;
		case 38:
			return WGPUTextureFormat_R16Uint;
		case 39:
			return WGPUTextureFormat_R8Uint;
		default:
			return WGPUTextureFormat_Undefined;
	}
}

static WGPUTextureFormat _wgsl_storage_format_from_name(const char *p_name, const char *p_limit) {
	const char *end = p_name;
	while (end < p_limit && *end != ',' && *end != '>' && *end != ' ') {
		end++;
	}
	const size_t len = (size_t)(end - p_name);
	struct FormatName {
		const char *name;
		WGPUTextureFormat format;
	};
	// The snorm/unorm 16-bit entries are deliberate: WebGPU has no such storage
	// format, and the preprocessor rewrites those declarations to the same-width
	// float format, so the layout has to agree with the rewrite.
	static const FormatName names[] = {
		{ "rgba8unorm", WGPUTextureFormat_RGBA8Unorm },
		{ "rgba8snorm", WGPUTextureFormat_RGBA8Snorm },
		{ "rgba8uint", WGPUTextureFormat_RGBA8Uint },
		{ "rgba8sint", WGPUTextureFormat_RGBA8Sint },
		{ "bgra8unorm", WGPUTextureFormat_BGRA8Unorm },
		{ "rgba16float", WGPUTextureFormat_RGBA16Float },
		{ "rgba16uint", WGPUTextureFormat_RGBA16Uint },
		{ "rgba16sint", WGPUTextureFormat_RGBA16Sint },
		{ "rgba16snorm", WGPUTextureFormat_RGBA16Float },
		{ "rgba16unorm", WGPUTextureFormat_RGBA16Float },
		{ "rgba32float", WGPUTextureFormat_RGBA32Float },
		{ "rgba32uint", WGPUTextureFormat_RGBA32Uint },
		{ "rgba32sint", WGPUTextureFormat_RGBA32Sint },
		{ "rg8unorm", WGPUTextureFormat_RG8Unorm },
		{ "rg8snorm", WGPUTextureFormat_RG8Snorm },
		{ "rg8uint", WGPUTextureFormat_RG8Uint },
		{ "rg8sint", WGPUTextureFormat_RG8Sint },
		{ "rg16float", WGPUTextureFormat_RG16Float },
		{ "rg16uint", WGPUTextureFormat_RG16Uint },
		{ "rg16sint", WGPUTextureFormat_RG16Sint },
		{ "rg16snorm", WGPUTextureFormat_RG16Float },
		{ "rg16unorm", WGPUTextureFormat_RG16Float },
		{ "rg32float", WGPUTextureFormat_RG32Float },
		{ "rg32uint", WGPUTextureFormat_RG32Uint },
		{ "rg32sint", WGPUTextureFormat_RG32Sint },
		{ "r8unorm", WGPUTextureFormat_R8Unorm },
		{ "r8snorm", WGPUTextureFormat_R8Snorm },
		{ "r8uint", WGPUTextureFormat_R8Uint },
		{ "r8sint", WGPUTextureFormat_R8Sint },
		{ "r16float", WGPUTextureFormat_R16Float },
		{ "r16uint", WGPUTextureFormat_R16Uint },
		{ "r16sint", WGPUTextureFormat_R16Sint },
		{ "r16snorm", WGPUTextureFormat_R16Float },
		{ "r16unorm", WGPUTextureFormat_R16Float },
		{ "r32float", WGPUTextureFormat_R32Float },
		{ "r32uint", WGPUTextureFormat_R32Uint },
		{ "r32sint", WGPUTextureFormat_R32Sint },
		{ "rgb10a2unorm", WGPUTextureFormat_RGB10A2Unorm },
		{ "rgb10a2uint", WGPUTextureFormat_RGB10A2Uint },
		{ "rg11b10ufloat", WGPUTextureFormat_RG11B10Ufloat },
	};
	for (const FormatName &e : names) {
		if (strlen(e.name) == len && strncmp(p_name, e.name, len) == 0) {
			return e.format;
		}
	}
	return WGPUTextureFormat_Undefined;
}

// =============================================================================
// Constructor / Destructor
// =============================================================================

RenderingDeviceDriverWebGPU::RenderingDeviceDriverWebGPU(RenderingContextDriverWebGPU *p_context_driver) {
	context_driver = p_context_driver;
}

RenderingDeviceDriverWebGPU::~RenderingDeviceDriverWebGPU() {
	for (const KeyValue<String, WGPURenderPipeline> &entry : region_clear_pipelines) {
		wgpuRenderPipelineRelease(entry.value);
	}
	for (const KeyValue<WGPUTextureFormat, ResolveComputePipeline> &entry : resolve_compute_pipelines) {
		wgpuComputePipelineRelease(entry.value.pipeline);
		wgpuBindGroupLayoutRelease(entry.value.bind_group_layout);
	}
	for (const KeyValue<uint64_t, WGPURenderPipeline> &entry : depth_rect_clear_pipelines) {
		wgpuRenderPipelineRelease(entry.value);
	}
	// Release push constant resources.
	if (push_constant_bind_group) {
		wgpuBindGroupRelease(push_constant_bind_group);
		push_constant_bind_group = nullptr;
	}
	if (push_constant_bind_group_layout) {
		wgpuBindGroupLayoutRelease(push_constant_bind_group_layout);
		push_constant_bind_group_layout = nullptr;
	}
	if (texture_clear_zero_buffer) {
		wgpuBufferDestroy(texture_clear_zero_buffer);
		wgpuBufferRelease(texture_clear_zero_buffer);
		texture_clear_zero_buffer = nullptr;
	}
	if (upload_ring) {
		wgpuBufferDestroy(upload_ring);
		wgpuBufferRelease(upload_ring);
		upload_ring = nullptr;
	}
	if (upload_ring_cpu) {
		memfree(upload_ring_cpu);
		upload_ring_cpu = nullptr;
	}
	if (push_constant_ring_buffer) {
		wgpuBufferRelease(push_constant_ring_buffer);
		push_constant_ring_buffer = nullptr;
	}
	if (empty_bind_group) {
		wgpuBindGroupRelease(empty_bind_group);
		empty_bind_group = nullptr;
	}
	if (empty_bind_group_layout) {
		wgpuBindGroupLayoutRelease(empty_bind_group_layout);
		empty_bind_group_layout = nullptr;
	}

	// Release fallback textures and views.
	if (fallback_float_texture_view) {
		wgpuTextureViewRelease(fallback_float_texture_view);
		fallback_float_texture_view = nullptr;
	}
	if (fallback_float_texture) {
		wgpuTextureRelease(fallback_float_texture);
		fallback_float_texture = nullptr;
	}
	if (fallback_cube_texture_view) {
		wgpuTextureViewRelease(fallback_cube_texture_view);
		fallback_cube_texture_view = nullptr;
	}
	if (fallback_cube_texture) {
		wgpuTextureRelease(fallback_cube_texture);
		fallback_cube_texture = nullptr;
	}
	if (fallback_ms_texture_view) {
		wgpuTextureViewRelease(fallback_ms_texture_view);
		fallback_ms_texture_view = nullptr;
	}
	if (fallback_ms_texture) {
		wgpuTextureRelease(fallback_ms_texture);
		fallback_ms_texture = nullptr;
	}

	// Release dummy samplers.
	if (dummy_filtering_sampler) {
		sampler_descriptors.erase(dummy_filtering_sampler);
		wgpuSamplerRelease(dummy_filtering_sampler);
		dummy_filtering_sampler = nullptr;
	}
	if (dummy_comparison_sampler) {
		sampler_descriptors.erase(dummy_comparison_sampler);
		wgpuSamplerRelease(dummy_comparison_sampler);
		dummy_comparison_sampler = nullptr;
	}
	if (dummy_nonfiltering_sampler) {
		sampler_descriptors.erase(dummy_nonfiltering_sampler);
		wgpuSamplerRelease(dummy_nonfiltering_sampler);
		dummy_nonfiltering_sampler = nullptr;
	}

	// Release aliasing stub buffer.
	if (aliasing_stub_buffer) {
		wgpuBufferRelease(aliasing_stub_buffer);
		aliasing_stub_buffer = nullptr;
	}

	// Release the stand-in attachments for side-effect-only passes.
	for (KeyValue<uint64_t, DummyAttachment> &kv : dummy_attachments) {
		wgpuTextureViewRelease(kv.value.view);
		wgpuTextureDestroy(kv.value.texture);
		wgpuTextureRelease(kv.value.texture);
	}
	dummy_attachments.clear();

	// Clean up readback cache — release persistent staging buffers and shadow memory.
	for (KeyValue<uint64_t, ReadbackEntry *> &kv : _readback_cache) {
		ReadbackEntry *entry = kv.value;
		if (entry->staging) {
			wgpuBufferDestroy(entry->staging); // See buffer_free: released-only buffers wait on a GC that never runs.
			wgpuBufferRelease(entry->staging);
		}
		if (entry->shadow) {
			memfree(entry->shadow);
		}
		memdelete(entry);
	}
	_readback_cache.clear();

	if (shader_container_format) {
		memdelete(shader_container_format);
		shader_container_format = nullptr;
	}
}

// =============================================================================
// GENERIC
// =============================================================================

Error RenderingDeviceDriverWebGPU::initialize(uint32_t p_device_index, uint32_t p_frame_count) {
	// Initialize Tint shader compiler (SPIR-V → WGSL).
	tint_wrapper_initialize();

	device = context_driver->get_device();
	queue = context_driver->get_queue();
	ERR_FAIL_COND_V(device == nullptr, ERR_CANT_CREATE);
	ERR_FAIL_COND_V(queue == nullptr, ERR_CANT_CREATE);

	frame_count = p_frame_count;

	// Frame counters are opt-in, because their cost lands in the worst possible
	// place: the slow-frame report does its work only on frames that are already
	// slow, and reading the clock crosses into JS on every frame. Resolved once
	// here rather than per frame, so a shipped build pays a single bool test.
	// Enable with ?aw3_perf in the URL, or by setting globalThis.__aw3_perf
	// before the engine starts — deliberately available in release builds, since
	// the release artifact is the one worth measuring.
#ifdef __EMSCRIPTEN__
	perf.enabled = EM_ASM_INT({
		try {
			return (globalThis['__aw3_perf'] ||
						   (globalThis.location && location.search.indexOf('aw3_perf') >= 0))
					? 1
					: 0;
		} catch (e) {
			return 0;
		}
	}) != 0;
#else
	perf.enabled = OS::get_singleton()->get_environment("AW3_WEBGPU_PERF") == "1";
#endif

	// Query device limits.
	_check_capabilities();

	// Create push constant ring buffer.
	{
		WGPUBufferDescriptor desc = {};
		desc.size = PUSH_CONSTANT_RING_SIZE;
		desc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst;
		desc.mappedAtCreation = false;
		push_constant_ring_buffer = wgpuDeviceCreateBuffer(device, &desc);
		ERR_FAIL_COND_V(push_constant_ring_buffer == nullptr, ERR_CANT_CREATE);
	}

	// Create a universal push constant bind group layout:
	//   PUSH_CONSTANT_RING_BINDING, all stages, uniform buffer with dynamic offset.
	// All shaders with push constants use this same layout for their push
	// constant slot in the pipeline layout (hasDynamicOffset=true allows
	// reusing one bind group with different ring buffer offsets per draw).
	{
		WGPUBindGroupLayoutEntry pc_entry = {};
		pc_entry.binding = PUSH_CONSTANT_RING_BINDING;
		pc_entry.visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment | WGPUShaderStage_Compute;
		pc_entry.buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
		pc_entry.buffer.hasDynamicOffset = true;
		pc_entry.buffer.minBindingSize = 0; // Flexible — works for any push constant size.

		WGPUBindGroupLayoutDescriptor layout_desc = {};
		layout_desc.entryCount = 1;
		layout_desc.entries = &pc_entry;
		push_constant_bind_group_layout = wgpuDeviceCreateBindGroupLayout(device, &layout_desc);
		ERR_FAIL_COND_V(push_constant_bind_group_layout == nullptr, ERR_CANT_CREATE);

		// Create the bind group (backed by the ring buffer).
		// Dynamic offset is applied at bind time via SetBindGroup(..., 1, &offset).
		WGPUBindGroupEntry bg_entry = {};
		bg_entry.binding = PUSH_CONSTANT_RING_BINDING;
		bg_entry.buffer = push_constant_ring_buffer;
		bg_entry.offset = 0;
		bg_entry.size = PUSH_CONSTANT_SLOT_ALIGNMENT;

		WGPUBindGroupDescriptor bg_desc = {};
		bg_desc.layout = push_constant_bind_group_layout;
		bg_desc.entryCount = 1;
		bg_desc.entries = &bg_entry;
		push_constant_bind_group = wgpuDeviceCreateBindGroup(device, &bg_desc);
		ERR_FAIL_COND_V(push_constant_bind_group == nullptr, ERR_CANT_CREATE);
	}

	// Create a persistent empty bind group for pipeline layout gaps.
	// Firefox/wgpu requires all bind group slots to be set before draw calls,
	// even if the BGL at that slot has zero entries.
	{
		WGPUBindGroupLayoutDescriptor empty_desc = {};
		empty_desc.entryCount = 0;
		empty_bind_group_layout = wgpuDeviceCreateBindGroupLayout(device, &empty_desc);
		ERR_FAIL_COND_V(empty_bind_group_layout == nullptr, ERR_CANT_CREATE);

		WGPUBindGroupDescriptor bg_desc = {};
		bg_desc.layout = empty_bind_group_layout;
		bg_desc.entryCount = 0;
		empty_bind_group = wgpuDeviceCreateBindGroup(device, &bg_desc);
		ERR_FAIL_COND_V(empty_bind_group == nullptr, ERR_CANT_CREATE);
	}

	// Create a small fallback float texture (4x4, RGBA8Unorm, all zeros).
	// Used when Godot provides a depth-format fallback texture to a BGL entry
	// that expects Float sample type. WebGPU requires format/sample-type match.
	{
		WGPUTextureDescriptor td = {};
		td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
		td.dimension = WGPUTextureDimension_2D;
		td.size = { 4, 4, 1 };
		td.format = WGPUTextureFormat_RGBA8Unorm;
		td.mipLevelCount = 1;
		td.sampleCount = 1;
		fallback_float_texture = wgpuDeviceCreateTexture(device, &td);
		if (fallback_float_texture) {
			WGPUTextureViewDescriptor vd = {};
			vd.format = WGPUTextureFormat_RGBA8Unorm;
			vd.dimension = WGPUTextureViewDimension_2D;
			vd.mipLevelCount = 1;
			vd.arrayLayerCount = 1;
			vd.aspect = WGPUTextureAspect_All;
			fallback_float_texture_view = wgpuTextureCreateView(fallback_float_texture, &vd);
		}
	}

	// Create fallback cube texture (4x4, 6 layers) for BGL entries expecting Cube views.
	{
		WGPUTextureDescriptor td = {};
		td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
		td.dimension = WGPUTextureDimension_2D;
		td.size = { 4, 4, 6 };
		td.format = WGPUTextureFormat_RGBA8Unorm;
		td.mipLevelCount = 1;
		td.sampleCount = 1;
		fallback_cube_texture = wgpuDeviceCreateTexture(device, &td);
		if (fallback_cube_texture) {
			WGPUTextureViewDescriptor vd = {};
			vd.format = WGPUTextureFormat_RGBA8Unorm;
			vd.dimension = WGPUTextureViewDimension_Cube;
			vd.mipLevelCount = 1;
			vd.arrayLayerCount = 6;
			vd.aspect = WGPUTextureAspect_All;
			fallback_cube_texture_view = wgpuTextureCreateView(fallback_cube_texture, &vd);
		}
	}

	// Create fallback multisampled texture (4x4, 4x MSAA, RenderAttachment usage
	// required for MSAA textures). Used by ResolveRasterShaderRD and similar MSAA
	// depth resolve shaders when the source is a depth format (can't be sampled
	// as UnfilterableFloat in WebGPU). The shader reads zeros but no GPU errors.
	{
		WGPUTextureDescriptor td = {};
		// MSAA textures require RenderAttachment usage; we never render to this
		// texture but the usage flag is still required by the WebGPU spec.
		td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_RenderAttachment;
		td.dimension = WGPUTextureDimension_2D;
		td.size = { 4, 4, 1 };
		td.format = WGPUTextureFormat_R32Float; // Non-filterable float.
		td.mipLevelCount = 1;
		td.sampleCount = 4;
		fallback_ms_texture = wgpuDeviceCreateTexture(device, &td);
		if (fallback_ms_texture) {
			WGPUTextureViewDescriptor vd = {};
			vd.format = WGPUTextureFormat_R32Float;
			vd.dimension = WGPUTextureViewDimension_2D;
			vd.mipLevelCount = 1;
			vd.arrayLayerCount = 1;
			vd.aspect = WGPUTextureAspect_All;
			fallback_ms_texture_view = wgpuTextureCreateView(fallback_ms_texture, &vd);
		}
	}

	// Create dummy samplers for BGL rebinding.
	// When a bind group must be re-created with a different BGL (Comparison↔Filtering),
	// these dummy samplers are substituted for the mismatched entries.
	{
		WGPUSamplerDescriptor sd = {};
		sd.addressModeU = WGPUAddressMode_ClampToEdge;
		sd.addressModeV = WGPUAddressMode_ClampToEdge;
		sd.addressModeW = WGPUAddressMode_ClampToEdge;
		sd.magFilter = WGPUFilterMode_Linear;
		sd.minFilter = WGPUFilterMode_Linear;
		sd.mipmapFilter = WGPUMipmapFilterMode_Linear;
		sd.maxAnisotropy = 1;
		dummy_filtering_sampler = wgpuDeviceCreateSampler(device, &sd);
		if (dummy_filtering_sampler) {
			sampler_descriptors.insert(dummy_filtering_sampler, sd);
		}

		WGPUSamplerDescriptor csd = {};
		csd.addressModeU = WGPUAddressMode_ClampToEdge;
		csd.addressModeV = WGPUAddressMode_ClampToEdge;
		csd.addressModeW = WGPUAddressMode_ClampToEdge;
		csd.magFilter = WGPUFilterMode_Linear;
		csd.minFilter = WGPUFilterMode_Linear;
		csd.mipmapFilter = WGPUMipmapFilterMode_Linear;
		csd.maxAnisotropy = 1;
		csd.compare = WGPUCompareFunction_Less;
		dummy_comparison_sampler = wgpuDeviceCreateSampler(device, &csd);
		if (dummy_comparison_sampler) {
			sampler_descriptors.insert(dummy_comparison_sampler, csd);
		}

		WGPUSamplerDescriptor nsd = {};
		nsd.addressModeU = WGPUAddressMode_ClampToEdge;
		nsd.addressModeV = WGPUAddressMode_ClampToEdge;
		nsd.addressModeW = WGPUAddressMode_ClampToEdge;
		nsd.magFilter = WGPUFilterMode_Nearest;
		nsd.minFilter = WGPUFilterMode_Nearest;
		nsd.mipmapFilter = WGPUMipmapFilterMode_Nearest;
		nsd.maxAnisotropy = 1;
		dummy_nonfiltering_sampler = wgpuDeviceCreateSampler(device, &nsd);
		if (dummy_nonfiltering_sampler) {
			sampler_descriptors.insert(dummy_nonfiltering_sampler, nsd);
		}
	}

	// Create aliasing stub buffer — substituted for duplicate writable storage buffer bindings
	// in the same uniform set. WebGPU forbids two writable storage bindings that alias the same
	// underlying buffer (Vulkan allows it via barriers). When Godot passes the same buffer for
	// both SourceEmission and DestEmission in the particle compute shader, we redirect the
	// second occurrence to this dummy buffer so the bind group passes validation.
	{
		WGPUBufferDescriptor stub_desc = {};
		stub_desc.size = ALIASING_STUB_BUFFER_SIZE;
		stub_desc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst;
		aliasing_stub_buffer = wgpuDeviceCreateBuffer(device, &stub_desc);
	}

	// Create shader container format.
	shader_container_format = memnew(RenderingShaderContainerFormatWebGPU);

	// Always-on: uncaptured error listener so WebGPU validation errors appear
	// in the browser console before any abort(). Lightweight — no extra API calls.
#ifdef __EMSCRIPTEN__
	MAIN_THREAD_EM_ASM({
		var d = Module['preinitializedWebGPUDevice'];
		if (d && !d._uncapturedPatched) {
			d.addEventListener('uncapturederror', function(e) { console.error('[Godot-WebGPU] uncaptured error: ' + e.error.constructor.name + ' | ' + e.error.message); });
			d._uncapturedPatched = true;
		}
		if (d && d.lost && !d._lostPatched) {
			d.lost.then(function(info) {
				console.error('[Godot-WebGPU] DEVICE LOST: reason=' + info.reason + ' | ' + info.message);
			});
			d._lostPatched = true;
		}
	});
#endif

	// Install main-thread JS diagnostic patches early — as soon as the device is
	// ready, before any pipelines are created. This ensures we intercept EVERY
	// createRenderPipeline/createShaderModule/createBindGroupLayout call. We also
	// kick off a parallel createRenderPipelineAsync() to catch validation errors
	// that the error-scope path misses (Dawn may defer validation past popErrorScope).
	//
	// Gated behind WEBGPU_VERBOSE because the parallel async pipeline creation
	// doubles every render-pipeline compile, and the per-module getCompilationInfo()
	// forces a sync compile path. On shiny_gen with ~383 shaders, leaving these on
	// adds ~12s to startup. Re-enable by uncommenting #define WEBGPU_VERBOSE above.
	// clang-format off
#if defined(WEBGPU_VERBOSE) && defined(__EMSCRIPTEN__)
	MAIN_THREAD_EM_ASM({
		var d = Module['preinitializedWebGPUDevice'];
		if (!d) {
			console.error('[DIAG-PATCH] preinitializedWebGPUDevice missing');
			return;
		}

		// Always-on uncaptured error logger.
		if (!d._uncapturedPatched) {
			d.addEventListener('uncapturederror', function(e) {
				console.error('[Godot] WebGPU uncaptured error: ' + e.error.constructor.name);
				console.error(e.error.message); });
			d._uncapturedPatched = true;
		}

		if (!d._pipelinePatched) {
			var origCreate = d.createRenderPipeline.bind(d);
			var origCreateAsync = d.createRenderPipelineAsync.bind(d);
			var pipeCount = 0;
			d.createRenderPipeline = function(desc) {
				var myId = pipeCount++;
				var label = (desc && desc.label) || '(unlabeled)';
				// Error-scope path (may miss deferred-validation errors).
				d.pushErrorScope('validation');
				var pipeline = origCreate(desc);
				d.popErrorScope().then(function(err) {
					if (err) {
						console.error('[JS-PCREATE-FAIL#' + myId + '] label="' + label + '" | ' + err.message.substring(0, 2000));
					}
				});
				// Parallel async path (authoritative — catches all validation errors).
				origCreateAsync(desc).then(function(_p){
												   // Success — no-op.
										   },
						function(err) {
					var msg = (err && err.message) ? err.message : String(err);
					console.error('[JS-PCREATE-ASYNC-FAIL#' + myId + '] label="' + label + '" | ' + msg.substring(0, 2000)); });
				// Log every ENTER so we can correlate JS IDs with Godot pipe#N.
				console.log('[JS-PCREATE-ENTER#' + myId + '] label="' + label + '"');
				return pipeline;
			}
			d._pipelinePatched = true;
			console.log('[DIAG-PATCH] createRenderPipeline patched on main thread (initialize)');
		}

		if (!d._shaderModPatched) {
			var origCreateMod = d.createShaderModule.bind(d);
			var modCount = 0;
			d.createShaderModule = function(desc) {
				var myId = modCount++;
				var label = (desc && desc.label) || '(unlabeled)';
				d.pushErrorScope('validation');
				var mod = origCreateMod(desc);
				d.popErrorScope().then(function(err) {
					if (err) {
						console.error('[JS-SMCREATE-FAIL#' + myId + '] label="' + label + '" | ' + err.message.substring(0, 2000));
					}
				});
				if (mod && mod.getCompilationInfo) {
					mod.getCompilationInfo().then(function(info) {
						if (!info || !info.messages || info.messages.length === 0) {
							return;
						}
						for (var i = 0; i < info.messages.length; i++) {
							var m = info.messages[i];
							if (m.type === 'error') {
								console.error('[JS-SMCOMPILE-ERR#' + myId + '] label="' + label + '" line=' + m.lineNum + ':' + m.linePos + ' | ' + m.message.substring(0, 1200));
							}
						}
					});
				}
				return mod;
			}
			d._shaderModPatched = true;
			console.log('[DIAG-PATCH] createShaderModule patched on main thread (initialize)');
		}

		if (!d._bglPatched) {
			var origBGL = d.createBindGroupLayout.bind(d);
			d.createBindGroupLayout = function(desc) {
				var label = (desc && desc.label) || '(unlabeled)';
				d.pushErrorScope('validation');
				var layout = origBGL(desc);
				d.popErrorScope().then(function(err) {
					if (err) {
						console.error('[JS-BGL-FAIL] label="' + label + '" | ' + err.message.substring(0, 2000));
					}
				});
				return layout;
			}
			d._bglPatched = true;
		}

		if (!d._plytPatched) {
			var origPLYT = d.createPipelineLayout.bind(d);
			d.createPipelineLayout = function(desc) {
				var label = (desc && desc.label) || '(unlabeled)';
				d.pushErrorScope('validation');
				var layout = origPLYT(desc);
				d.popErrorScope().then(function(err) {
					if (err) {
						console.error('[JS-PLYT-FAIL] label="' + label + '" | ' + err.message.substring(0, 2000));
					}
				});
				return layout;
			}
			d._plytPatched = true;
		}
	});
#endif // WEBGPU_VERBOSE
	// clang-format on

	return OK;
}

void RenderingDeviceDriverWebGPU::_check_capabilities() {
	capabilities.device_family = DEVICE_UNKNOWN;
	capabilities.version_major = 1;
	capabilities.version_minor = 0;

	// Query actual device limits.
	device_limits = WGPU_LIMITS_INIT;
	WGPUStatus status = wgpuDeviceGetLimits(device, &device_limits);
	if (status != WGPUStatus_Success) {
		WARN_PRINT("WebGPU: Failed to query device limits, using spec minimums.");
	} else {
		print_verbose(vformat("WebGPU: Device limits: sampled textures/stage=%d, samplers/stage=%d, bind groups=%d.",
				device_limits.maxSampledTexturesPerShaderStage,
				device_limits.maxSamplersPerShaderStage,
				device_limits.maxBindGroups));
	}

	// Check for timestamp query support.
	// NOTE: Timestamp query readback is disabled for now. The async mapAsync
	// on the readback buffer can get permanently stuck in "mapping pending" state
	// when frames are slow (emdawnwebgpu does not reliably cancel pending maps via
	// wgpuBufferUnmap). This causes "buffer used in submit while mapped" validation
	// errors that corrupt rendering. GPU timestamp profiling is sacrificed — the
	// profiler reports "gpu=N/A" — but rendering correctness is preserved.
	// TODO: Re-enable once emdawnwebgpu properly implements unmap-cancels-pending-map.
#ifdef __EMSCRIPTEN__
	timestamp_supported = false;
	if (wgpuDeviceHasFeature(device, WGPUFeatureName_TimestampQuery)) {
		print_verbose("WebGPU: Timestamp query feature is available (readback disabled due to buffer mapping issue).");
	}
#else
	timestamp_supported = wgpuDeviceHasFeature(device, WGPUFeatureName_TimestampQuery);
	if (timestamp_supported) {
		print_verbose("WebGPU: Timestamp query feature is available.");
	}
#endif

	// float32-filterable: required for linear sampling of R32Float / RG32Float / RGBA32Float.
	// Forward Mobile's HDR post-processing path samples 32F render targets with linear
	// samplers, so without this feature those samplers must fall back to NEAREST.
	const bool disable_float32_filtering = (OS::get_singleton()->get_cmdline_user_args().find("--webgpu-no-float32-filterable") != nullptr);
	float32_filterable_supported = !disable_float32_filtering && wgpuDeviceHasFeature(device, WGPUFeatureName_Float32Filterable);
	if (float32_filterable_supported) {
		print_verbose("WebGPU: float32-filterable feature is available.");
	} else {
		WARN_PRINT("WebGPU: float32-filterable feature NOT available — 32F linear sampling will fall back to nearest.");
	}

	// float32-blendable: required for blending on R32Float / RG32Float / RGBA32Float
	// render targets. Without this, blend operations on float32 targets silently fail
	// (particles, post-processing compositing).
	float32_blendable_supported = wgpuDeviceHasFeature(device, WGPUFeatureName_Float32Blendable);

	// depth-clip-control: lets a pipeline ask for depth clamping instead of clipping.
	depth_clip_control_supported = wgpuDeviceHasFeature(device, WGPUFeatureName_DepthClipControl);
	if (!depth_clip_control_supported) {
		WARN_PRINT("WebGPU: depth-clip-control feature NOT available — depth clamp will be ignored.");
	}
	if (float32_blendable_supported) {
		print_verbose("WebGPU: float32-blendable feature is available.");
	} else {
		WARN_PRINT("WebGPU: float32-blendable feature NOT available — blend on float32 targets will be disabled.");
	}

	// Test-only opt-in, usable on capable hardware to exercise fallback paths.
	const bool force_fallbacks = (OS::get_singleton()->get_cmdline_user_args().find("--webgpu-force-fallbacks") != nullptr);
	// Emscripten 4.0.11's emdawnwebgpu header predates the tier feature enums.
	// Query the imported device's enabled features, not adapter support, so
	// newer browsers can expose the tiers with that supported older SDK.
#ifdef __EMSCRIPTEN__
	const uint32_t texture_format_tiers = EM_ASM_INT({
		var js_device = WebGPU.getJsObject($0);
		return (js_device.features.has("texture-formats-tier1") ? 1 : 0) |
				(js_device.features.has("texture-formats-tier2") ? 2 : 0); }, device);
	has_texture_formats_tier1 = !force_fallbacks && (texture_format_tiers & 1);
	has_texture_formats_tier2 = !force_fallbacks && (texture_format_tiers & 2);
#else
	has_texture_formats_tier1 = !force_fallbacks && wgpuDeviceHasFeature(device, WGPUFeatureName_TextureFormatsTier1);
	has_texture_formats_tier2 = !force_fallbacks && wgpuDeviceHasFeature(device, WGPUFeatureName_TextureFormatsTier2);
#endif
	// texture-formats-tier1 adds storage binding support for r8unorm, rg8unorm, etc.
	if (has_texture_formats_tier1) {
		print_verbose("WebGPU: texture-formats-tier1 feature is available — r8/rg8 storage formats supported natively.");
	}

	if (has_texture_formats_tier2) {
		print_verbose("WebGPU: texture-formats-tier2 feature is available.");
	}

	// readonly-and-readwrite-storage-textures: allows read and read_write access
	// modes on storage textures. Without this, only write-only is valid.
	WGPUInstance webgpu_instance = context_driver ? context_driver->get_instance() : nullptr;
	has_rw_storage_textures = !force_fallbacks && webgpu_instance && wgpuInstanceHasWGSLLanguageFeature(webgpu_instance, WGPUWGSLLanguageFeatureName_ReadonlyAndReadwriteStorageTextures);
	if (has_rw_storage_textures) {
		print_verbose("WebGPU: readonly-and-readwrite-storage-textures feature is available.");
	} else {
		print_verbose("WebGPU: readonly-and-readwrite-storage-textures NOT available — will split read_write storage textures.");
	}

	// Optional texture-compression families. The JS shell opts in to these when
	// the adapter supports them; we must match that here so Godot only advertises
	// the corresponding DataFormats when they'll actually work.
	has_texture_compression_bc = wgpuDeviceHasFeature(device, WGPUFeatureName_TextureCompressionBC);
	has_texture_compression_etc2 = wgpuDeviceHasFeature(device, WGPUFeatureName_TextureCompressionETC2);
	has_texture_compression_astc = wgpuDeviceHasFeature(device, WGPUFeatureName_TextureCompressionASTC);
	if (has_texture_compression_bc) {
		print_verbose("WebGPU: texture-compression-bc feature is available.");
	}
	if (has_texture_compression_etc2) {
		print_verbose("WebGPU: texture-compression-etc2 feature is available.");
	}
	if (has_texture_compression_astc) {
		print_verbose("WebGPU: texture-compression-astc feature is available.");
	}

	// Multiview not supported in WebGPU.
	multiview_capabilities.is_supported = false;

	// Fragment shading rate not supported.
	fsr_capabilities = {};

	// Fragment density map not supported.
	fdm_capabilities = {};
}

// =============================================================================
// BUFFERS
// =============================================================================

RDD::BufferID RenderingDeviceDriverWebGPU::buffer_create(uint64_t p_size, BitField<BufferUsageBits> p_usage, MemoryAllocationType p_allocation_type, uint64_t p_frames_drawn) {
	WGBuffer *buf = new WGBuffer();

	// WebGPU buffer sizes must be a multiple of 4.
	uint64_t aligned_size = (p_size + 3) & ~3ULL;

	// Task 7.5: BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT means Godot wants to rotate
	// through `frame_count` slices of this buffer. Each slice must be aligned to
	// the device's minUniformBufferOffsetAlignment (typically 256) because the
	// slice offset is passed as a dynamic offset to wgpuRenderPassEncoderSetBindGroup,
	// and dynamic offsets must be multiples of that alignment. Without this
	// alignment pass, the original Phase 7 commit (8d48436801) would fail validation
	// whenever p_size was not already a 256-multiple.
	const bool is_dynamic_persistent = p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT);
	if (is_dynamic_persistent && frame_count > 1) {
		uint32_t alignment = device_limits.minUniformBufferOffsetAlignment;
		if (alignment == 0 || alignment == WGPU_LIMIT_U32_UNDEFINED) {
			alignment = 256; // WebGPU spec default minimum.
		}
		aligned_size = (aligned_size + alignment - 1) & ~(uint64_t)(alignment - 1);
		buf->per_frame_size = aligned_size;
		aligned_size *= frame_count;
		buf->frame_idx = 0; // Mark as dynamic — first slice is index 0.
	}

	buf->usage = _buffer_usage_to_wgpu(p_usage);
	buf->usage |= WGPUBufferUsage_CopyDst; // Always allow writes.
	buf->size = aligned_size;

	// Don't add MapRead to generic CPU buffers — it conflicts with CopySrc.
	// Compute readback uses buffer_get_data_direct() which creates its own
	// staging buffer with the correct CopyDst|MapRead usage.
	//
	// Task 7.8: Narrow exception — a "CPU + TRANSFER_TO + no TRANSFER_FROM"
	// buffer is a pure GPU→CPU staging buffer (dest-only, never the source of
	// another copy). For these, WebGPU spec permits MapRead (since CopySrc is
	// not present, there's no CopySrc↔MapRead conflict), and the existing
	// buffer_map() async-readback codepath needs MapRead to be valid.
	const bool wants_transfer_to = p_usage.has_flag(BUFFER_USAGE_TRANSFER_TO_BIT);
	const bool wants_transfer_from = p_usage.has_flag(BUFFER_USAGE_TRANSFER_FROM_BIT);
	if (p_allocation_type == MEMORY_ALLOCATION_TYPE_CPU && wants_transfer_to && !wants_transfer_from) {
		buf->is_readback = true;
		buf->usage |= WGPUBufferUsage_MapRead;
		// CopySrc must NOT be set for MapRead to be legal; _buffer_usage_to_wgpu
		// derives CopySrc from TRANSFER_FROM_BIT, which we've just confirmed is off.
	}

	WGPUBufferDescriptor desc = {};
	desc.size = aligned_size;
	desc.usage = buf->usage;
	desc.mappedAtCreation = false;

	buf->handle = wgpuDeviceCreateBuffer(device, &desc);
	if (buf->handle == nullptr) {
		delete buf;
		ERR_FAIL_V(BufferID());
	}

	return BufferID(buf);
}

RDD::BufferID RenderingDeviceDriverWebGPU::buffer_create_with_data(uint64_t p_size, BitField<BufferUsageBits> p_usage, MemoryAllocationType p_allocation_type, const uint8_t *p_data, uint64_t p_data_size) {
	WGBuffer *buf = new WGBuffer();

	uint64_t aligned_size = (p_size + 3) & ~3ULL;

	buf->usage = _buffer_usage_to_wgpu(p_usage);
	buf->usage |= WGPUBufferUsage_CopyDst; // Always allow writes.
	buf->size = aligned_size;

	WGPUBufferDescriptor desc = {};
	desc.size = aligned_size;
	desc.usage = buf->usage;
	desc.mappedAtCreation = true;

	buf->handle = wgpuDeviceCreateBuffer(device, &desc);
	if (buf->handle == nullptr) {
		delete buf;
		ERR_FAIL_V(BufferID());
	}

	// Write initial data directly into the mapped range — no staging buffer,
	// no wgpuQueueWriteBuffer, no command encoder copy needed.
	void *mapped = wgpuBufferGetMappedRange(buf->handle, 0, aligned_size);
	if (mapped) {
		memcpy(mapped, p_data, p_data_size);
		// Zero-fill any padding between data end and aligned buffer size.
		if (aligned_size > p_data_size) {
			memset((uint8_t *)mapped + p_data_size, 0, aligned_size - p_data_size);
		}
	}
	wgpuBufferUnmap(buf->handle);

	return BufferID(buf);
}

bool RenderingDeviceDriverWebGPU::buffer_set_texel_format(BufferID p_buffer, DataFormat p_format) {
	// WebGPU has no texel buffer views. Stub: store format, emulate later if needed.
	return true;
}

void RenderingDeviceDriverWebGPU::buffer_free(BufferID p_buffer) {
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL(buf);

	// Drop any readback-cache entry for this buffer.
	uint64_t key = (uint64_t)(uintptr_t)buf;
	if (_readback_cache.has(key)) {
		ReadbackEntry *entry = _readback_cache[key];
		if (!entry->map_complete) {
			entry->cancelled = true;
		} else {
			if (entry->staging) {
				wgpuBufferDestroy(entry->staging); // See buffer_free: released-only buffers wait on a GC that never runs.
				wgpuBufferRelease(entry->staging);
			}
			if (entry->shadow) {
				memfree(entry->shadow);
			}
			memdelete(entry);
		}
		_readback_cache.erase(key);
	}

	// If an async map callback is in flight for this buffer, mark it freed
	// and let the callback handle cleanup (use-after-free prevention).
	if (buf->map_pending) {
		buf->freed = true;
		return;
	}

	// A freed buffer must not linger in the pending-upload queue (dangling
	// pointer at the next flush). RD frees deferred, so this is rare.
	if (!buf->pending_upload_spans.is_empty()) {
		buf->pending_upload_spans.clear();
		_staging_upload_queue.erase(buf);
	}
	if (buf->flush_compare) {
		memfree(buf->flush_compare);
	}
	if (buf->handle) {
		// Destroy, don't just release: Release only drops the wasm-side handle
		// and leaves the GPU allocation to JS garbage collection, which cannot
		// see GPU memory pressure and under load never runs — a fight leaked
		// ~70k buffers/minute this way. Destroy deallocates deterministically;
		// in-flight queue work is safe (the implementation defers the actual
		// deallocation), and RD only frees past the frame fence anyway.
		wgpuBufferDestroy(buf->handle);
		wgpuBufferRelease(buf->handle);
	}
	if (buf->shadow_map) {
		memfree(buf->shadow_map);
	}
	delete buf;
}

uint64_t RenderingDeviceDriverWebGPU::buffer_get_allocation_size(BufferID p_buffer) {
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL_V(buf, 0);
	return buf->size;
}

// Callback for deferred buffer map readback (same signature as _timestamp_readback_callback).
// Copies GPU buffer data into the WGBuffer shadow_map when the async map resolves.
static void _buffer_deferred_map_cb(WGPUMapAsyncStatus p_status, WGPUStringView p_message, void *p_userdata1, void *p_userdata2) {
	WGBuffer *buf = (WGBuffer *)p_userdata1;
	if (!buf) {
		return;
	}

	buf->map_pending = false;

	// Buffer was freed while this async map was in flight.
	if (buf->freed) {
		if (buf->handle) {
			if (p_status == WGPUMapAsyncStatus_Success) {
				wgpuBufferUnmap(buf->handle);
			}
			wgpuBufferDestroy(buf->handle); // See buffer_free: GC never reclaims released-only buffers.
			wgpuBufferRelease(buf->handle);
		}
		if (buf->shadow_map) {
			memfree(buf->shadow_map);
		}
		delete buf;
		return;
	}

	if (p_status == WGPUMapAsyncStatus_Success) {
		const void *mapped = wgpuBufferGetConstMappedRange(buf->handle, 0, buf->size);
		if (mapped && buf->shadow_map) {
			memcpy(buf->shadow_map, mapped, buf->size);
		}
		wgpuBufferUnmap(buf->handle);
	} else {
		ERR_PRINT(vformat("WebGPU _buffer_deferred_map_cb: FAILED status=%d", (int)p_status));
	}
	buf->map_complete = true;
}

uint8_t *RenderingDeviceDriverWebGPU::buffer_map(BufferID p_buffer) {
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL_V(buf, nullptr);

	// For readback buffers (staging buffers used by buffer_get_data), perform
	// async map to get actual GPU data.  This is critical for compute shader
	// readback, screenshot capture, and any CPU-side read of GPU results.
	//
	// The pattern: wgpuBufferMapAsync with AllowSpontaneous callback mode,
	// then wgpuQueueSubmit (empty) to flush, followed by polling via
	// wgpuBufferGetMapState until the map completes.
	if (buf->is_readback && buf->handle) {
		// WebGPU async readback: the buffer may have been mapped by
		// buffer_initiate_async_map() (called after GPU submit). We try
		// ProcessEvents to deliver any pending callbacks, and also check the
		// map state directly — if the buffer is Mapped, we can read it now
		// even if the C callback hasn't fired yet.
		if (!buf->shadow_map) {
			buf->shadow_map = (uint8_t *)memalloc(buf->size);
			memset(buf->shadow_map, 0, buf->size);
		}

#ifndef __EMSCRIPTEN__
		// Native Dawn can block, as fence_wait does, so a synchronous read gets its data:
		// a buffer nobody has asked to map yet (buffer_get_data's staging buffer, whose copy
		// the caller has already flushed and waited for) is mapped now, and a pending map is
		// waited for. Returning the shadow unfilled handed callers zeros (mesh arrays read back
		// as all-zero vertices). Only the browser has to take whatever has landed (below).
		if (!buf->map_complete) {
			if (!buf->map_pending && wgpuBufferGetMapState(buf->handle) == WGPUBufferMapState_Unmapped) {
				buffer_initiate_async_map(p_buffer);
			}
			if (buf->map_pending) {
				_wait_for_map(buf->map_future);
			}
		}
#endif

		// Try to deliver pending callbacks.
		WGPUInstance inst = context_driver ? context_driver->get_instance() : nullptr;
		if (inst) {
			wgpuInstanceProcessEvents(inst);
		}

		// If the callback already fired, shadow has data.
		if (buf->map_complete) {
			buf->map_complete = false;
			return buf->shadow_map;
		}

		// Callback didn't fire, but check if the buffer is mapped anyway.
		// emdawnwebgpu may have completed the map at the JS level even
		// though the C callback hasn't been delivered yet.
		WGPUBufferMapState state = wgpuBufferGetMapState(buf->handle);
		if (state == WGPUBufferMapState_Mapped) {
			const void *mapped = wgpuBufferGetConstMappedRange(buf->handle, 0, buf->size);
			if (mapped) {
				memcpy(buf->shadow_map, mapped, buf->size);
				// Buffer was mapped at JS level before C callback fired.
			}
			wgpuBufferUnmap(buf->handle);
			return buf->shadow_map;
		}

		return buf->shadow_map;
	}

	// For non-readback buffers, use the shadow CPU buffer (for upload staging).
	// Mark dirty so buffer_unmap() will flush to GPU.
	if (!buf->shadow_map) {
		buf->shadow_map = (uint8_t *)memalloc(buf->size);
		memset(buf->shadow_map, 0, buf->size);
	}
	buf->map_dirty = true;
	return buf->shadow_map;
}

void RenderingDeviceDriverWebGPU::buffer_unmap(BufferID p_buffer) {
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL(buf);
	if (buf->shadow_map && buf->map_dirty) {
		// Flush only the dirty range if one was set, otherwise fall back to the
		// full buffer. command_copy_buffer_to_texture and command_copy_buffer
		// clear map_dirty after handling the transfer themselves, so in practice
		// this path is only hit for persistent dynamic buffers or unknown callers.
		uint64_t flush_offset = 0;
		uint64_t flush_size = buf->size;
		if (buf->dirty_end > buf->dirty_offset) {
			flush_offset = buf->dirty_offset;
			flush_size = buf->dirty_end - buf->dirty_offset;
		}
		wgpuQueueWriteBuffer(queue, buf->handle, flush_offset, buf->shadow_map + flush_offset, flush_size);
		buf->map_dirty = false;
		buf->dirty_offset = 0;
		buf->dirty_end = 0;
	}
}

uint8_t *RenderingDeviceDriverWebGPU::buffer_persistent_map_advance(BufferID p_buffer, uint64_t p_frames_drawn) {
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL_V(buf, nullptr);
	if (!buf->shadow_map) {
		buf->shadow_map = (uint8_t *)memalloc(buf->size);
		memset(buf->shadow_map, 0, buf->size);
	}
	// Task 7.5: For dynamic persistent buffers, rotate to the next slice and
	// return a pointer into that slice. Godot writes one frame's worth of data
	// here, and the GPU reads from `frame_idx * per_frame_size` via dynamic offset.
	// buffer_flush() receives the exact logical range written within this slice.
	if (buf->is_dynamic() && buf->per_frame_size > 0 && frame_count > 1) {
		buf->frame_idx = (buf->frame_idx + 1) % frame_count;
		uint64_t slice_offset = (uint64_t)buf->frame_idx * buf->per_frame_size;
		return buf->shadow_map + slice_offset;
	}
	return buf->shadow_map;
}

uint64_t RenderingDeviceDriverWebGPU::buffer_get_dynamic_offsets(Span<BufferID> p_buffers) {
	// Task 7.5: Standalone path — packs frame_idx for each dynamic buffer into
	// 2-bit shifted slots (matching the Vulkan pattern). Consumed by the render
	// graph for buffers passed to command_render_bind_vertex_buffers (which
	// currently doesn't honor dynamic offsets on WebGPU; harmless to return here).
	uint64_t mask = 0;
	uint64_t shift = 0;
	for (const BufferID &bid : p_buffers) {
		const WGBuffer *buf = (const WGBuffer *)bid.id;
		if (!buf || !buf->is_dynamic()) {
			continue;
		}
		mask |= (uint64_t)buf->frame_idx << shift;
		shift += 2; // Matches Vulkan: frame_count never exceeds 4.
	}
	return mask;
}

void RenderingDeviceDriverWebGPU::buffer_flush(BufferID p_buffer, uint64_t p_offset, uint64_t p_size) {
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	if (buf && buf->shadow_map) {
		const uint64_t logical_size = buf->is_dynamic() ? buf->per_frame_size : buf->size;
		ERR_FAIL_COND(p_offset > logical_size);
		const uint64_t requested_size = p_size > 0 ? p_size : logical_size - p_offset;
		ERR_FAIL_COND(requested_size > logical_size - p_offset);
		if (requested_size == 0) {
			return;
		}

		// queue.writeBuffer requires 4-byte-aligned offsets and sizes. Expand
		// partial updates outwards; the shadow map contains the authoritative
		// neighboring bytes, so including them does not change buffer contents.
		const uint64_t range_start = p_offset & ~3ULL;
		const uint64_t range_end = MIN((p_offset + requested_size + 3) & ~3ULL, logical_size);
		const uint64_t flush_size = range_end - range_start;
		const uint64_t slice_offset = buf->is_dynamic() ? (uint64_t)buf->frame_idx * buf->per_frame_size : 0;
		const uint64_t flush_offset = slice_offset + range_start;

		// Dynamic persistent buffers are CPU-written through this path. Compare
		// only the populated range supplied by the renderer, rather than scanning
		// the entire capacity to find its last changed byte. This preserves the
		// static-frame upload skip without walking megabytes of unused tail data
		// in active scenes.
		if (buf->is_dynamic() && flush_size > 0) {
			if (!buf->flush_compare) {
				buf->flush_compare = (uint8_t *)memalloc(buf->size);
				memset(buf->flush_compare, 0, buf->size);
			}
			const uint8_t *cur = buf->shadow_map + flush_offset;
			uint8_t *prev = buf->flush_compare + flush_offset;
			if (memcmp(cur, prev, flush_size) == 0) {
				buf->dirty_offset = 0;
				buf->dirty_end = 0;
				return; // Identical to what the GPU already has.
			}
			memcpy(prev, cur, flush_size);
		}

		wgpuQueueWriteBuffer(queue, buf->handle, flush_offset, buf->shadow_map + flush_offset, flush_size);
		buf->dirty_offset = 0;
		buf->dirty_end = 0;
	}
}

void RenderingDeviceDriverWebGPU::buffer_write_direct(BufferID p_buffer, uint64_t p_offset, uint64_t p_size, const void *p_data) {
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL(buf);
	uint64_t aligned_size = (p_size + 3) & ~3ULL;
	wgpuQueueWriteBuffer(queue, buf->handle, p_offset, p_data, aligned_size);
}

uint64_t RenderingDeviceDriverWebGPU::buffer_get_device_address(BufferID p_buffer) {
	return 0; // No device addresses in WebGPU.
}

void RenderingDeviceDriverWebGPU::buffer_initiate_async_map(BufferID p_buffer) {
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	if (!buf || !buf->is_readback || !buf->handle) {
		WARN_PRINT("WebGPU buffer_initiate_async_map: skipped (null/not-readback)");
		return;
	}

	// Consume any completed previous map so shadow_map has its data,
	// then start a fresh map for the data the GPU just wrote.
	if (buf->map_complete) {
		buf->map_complete = false;
	}

	// Only initiate if the buffer isn't already pending a map.
	WGPUBufferMapState state = wgpuBufferGetMapState(buf->handle);
	if (state == WGPUBufferMapState_Unmapped) {
		if (!buf->shadow_map) {
			buf->shadow_map = (uint8_t *)memalloc(buf->size);
			memset(buf->shadow_map, 0, buf->size);
		}
		buf->map_pending = true;
		WGPUBufferMapCallbackInfo cb = {};
		cb.mode = WGPUCallbackMode_AllowSpontaneous;
		cb.callback = _buffer_deferred_map_cb;
		cb.userdata1 = buf;
		buf->map_future = wgpuBufferMapAsync(buf->handle, WGPUMapMode_Read, 0, buf->size, cb);
	} else {
		// Buffer already pending or mapped, skip duplicate mapAsync.
	}
}

uint32_t RenderingDeviceDriverWebGPU::texture_get_gpu_pixel_size(TextureID p_texture) {
	WGTexture *tex = (WGTexture *)(p_texture.id);
	if (!tex || tex->rd_format == DATA_FORMAT_MAX) {
		return 0;
	}
	uint32_t gpu_size = wgpu_format_pixel_size(tex->format);
	uint32_t rd_size = get_image_format_pixel_size(tex->rd_format);
	return (gpu_size != rd_size) ? gpu_size : 0;
}

static WebGPUTextureConversion::Format _conversion_format(RDD::DataFormat p_format) {
	using E = WebGPUTextureConversion::Encoding;
	switch (p_format) {
		case RDD::DATA_FORMAT_R8_UNORM:
			return { E::UNORM8, 1 };
		case RDD::DATA_FORMAT_R8_SNORM:
			return { E::SNORM8, 1 };
		case RDD::DATA_FORMAT_R8_UINT:
			return { E::UINT8, 1 };
		case RDD::DATA_FORMAT_R8_SINT:
			return { E::SINT8, 1 };
		case RDD::DATA_FORMAT_R8G8_UNORM:
			return { E::UNORM8, 2 };
		case RDD::DATA_FORMAT_R8G8_SNORM:
			return { E::SNORM8, 2 };
		case RDD::DATA_FORMAT_R8G8_UINT:
			return { E::UINT8, 2 };
		case RDD::DATA_FORMAT_R8G8_SINT:
			return { E::SINT8, 2 };
		case RDD::DATA_FORMAT_R8G8B8A8_UNORM:
			return { E::UNORM8, 4 };
		case RDD::DATA_FORMAT_R8G8B8A8_SNORM:
			return { E::SNORM8, 4 };
		case RDD::DATA_FORMAT_R8G8B8A8_UINT:
			return { E::UINT8, 4 };
		case RDD::DATA_FORMAT_R8G8B8A8_SINT:
			return { E::SINT8, 4 };
		case RDD::DATA_FORMAT_R16_SFLOAT:
			return { E::FLOAT16, 1 };
		case RDD::DATA_FORMAT_R16_UINT:
			return { E::UINT16, 1 };
		case RDD::DATA_FORMAT_R16_SINT:
			return { E::SINT16, 1 };
		case RDD::DATA_FORMAT_R16G16_SFLOAT:
			return { E::FLOAT16, 2 };
		case RDD::DATA_FORMAT_R16G16_UINT:
			return { E::UINT16, 2 };
		case RDD::DATA_FORMAT_R16G16_SINT:
			return { E::SINT16, 2 };
		case RDD::DATA_FORMAT_R16G16B16A16_SFLOAT:
			return { E::FLOAT16, 4 };
		case RDD::DATA_FORMAT_R16G16B16A16_UINT:
			return { E::UINT16, 4 };
		case RDD::DATA_FORMAT_R16G16B16A16_SINT:
			return { E::SINT16, 4 };
		case RDD::DATA_FORMAT_R32_SFLOAT:
			return { E::FLOAT32, 1 };
		case RDD::DATA_FORMAT_R32_UINT:
			return { E::UINT32, 1 };
		case RDD::DATA_FORMAT_R32_SINT:
			return { E::SINT32, 1 };
		case RDD::DATA_FORMAT_R32G32_SFLOAT:
			return { E::FLOAT32, 2 };
		case RDD::DATA_FORMAT_R32G32_UINT:
			return { E::UINT32, 2 };
		case RDD::DATA_FORMAT_R32G32_SINT:
			return { E::SINT32, 2 };
		case RDD::DATA_FORMAT_R32G32B32A32_SFLOAT:
			return { E::FLOAT32, 4 };
		case RDD::DATA_FORMAT_R32G32B32A32_UINT:
			return { E::UINT32, 4 };
		case RDD::DATA_FORMAT_R32G32B32A32_SINT:
			return { E::SINT32, 4 };
		case RDD::DATA_FORMAT_A2B10G10R10_UNORM_PACK32:
			return { E::RGB10A2_UNORM, 4 };
		case RDD::DATA_FORMAT_A2B10G10R10_UINT_PACK32:
			return { E::RGB10A2_UINT, 4 };
		case RDD::DATA_FORMAT_B10G11R11_UFLOAT_PACK32:
			return { E::RG11B10_UFLOAT, 3 };
		default:
			return {};
	}
}

static WebGPUTextureConversion::Format _conversion_format(WGPUTextureFormat p_format) {
	using E = WebGPUTextureConversion::Encoding;
	switch (p_format) {
		case WGPUTextureFormat_R8Unorm:
			return { E::UNORM8, 1 };
		case WGPUTextureFormat_R8Snorm:
			return { E::SNORM8, 1 };
		case WGPUTextureFormat_R8Uint:
			return { E::UINT8, 1 };
		case WGPUTextureFormat_R8Sint:
			return { E::SINT8, 1 };
		case WGPUTextureFormat_RG8Unorm:
			return { E::UNORM8, 2 };
		case WGPUTextureFormat_RG8Snorm:
			return { E::SNORM8, 2 };
		case WGPUTextureFormat_RG8Uint:
			return { E::UINT8, 2 };
		case WGPUTextureFormat_RG8Sint:
			return { E::SINT8, 2 };
		case WGPUTextureFormat_RGBA8Unorm:
			return { E::UNORM8, 4 };
		case WGPUTextureFormat_RGBA8Snorm:
			return { E::SNORM8, 4 };
		case WGPUTextureFormat_RGBA8Uint:
			return { E::UINT8, 4 };
		case WGPUTextureFormat_RGBA8Sint:
			return { E::SINT8, 4 };
		case WGPUTextureFormat_R16Uint:
			return { E::UINT16, 1 };
		case WGPUTextureFormat_R16Sint:
			return { E::SINT16, 1 };
		case WGPUTextureFormat_R16Float:
			return { E::FLOAT16, 1 };
		case WGPUTextureFormat_RG16Uint:
			return { E::UINT16, 2 };
		case WGPUTextureFormat_RG16Sint:
			return { E::SINT16, 2 };
		case WGPUTextureFormat_RG16Float:
			return { E::FLOAT16, 2 };
		case WGPUTextureFormat_RGBA16Uint:
			return { E::UINT16, 4 };
		case WGPUTextureFormat_RGBA16Sint:
			return { E::SINT16, 4 };
		case WGPUTextureFormat_RGBA16Float:
			return { E::FLOAT16, 4 };
		case WGPUTextureFormat_R32Uint:
			return { E::UINT32, 1 };
		case WGPUTextureFormat_R32Sint:
			return { E::SINT32, 1 };
		case WGPUTextureFormat_R32Float:
			return { E::FLOAT32, 1 };
		case WGPUTextureFormat_RG32Uint:
			return { E::UINT32, 2 };
		case WGPUTextureFormat_RG32Sint:
			return { E::SINT32, 2 };
		case WGPUTextureFormat_RG32Float:
			return { E::FLOAT32, 2 };
		case WGPUTextureFormat_RGBA32Uint:
			return { E::UINT32, 4 };
		case WGPUTextureFormat_RGBA32Sint:
			return { E::SINT32, 4 };
		case WGPUTextureFormat_RGBA32Float:
			return { E::FLOAT32, 4 };
		default:
			return {};
	}
}

void RenderingDeviceDriverWebGPU::texture_readback_convert(TextureID p_texture,
		const uint8_t *p_src, uint32_t p_src_pitch,
		uint8_t *p_dst, uint32_t p_dst_pitch,
		uint32_t p_width, uint32_t p_height) {
	WGTexture *tex = (WGTexture *)p_texture.id;
	ERR_FAIL_NULL(tex);
	const uint32_t gpu_size = wgpu_format_pixel_size(tex->format);
	const uint32_t rd_size = get_image_format_pixel_size(tex->rd_format);
	if (gpu_size == rd_size) {
		for (uint32_t y = 0; y < p_height; y++) {
			memcpy(p_dst + uint64_t(y) * p_dst_pitch, p_src + uint64_t(y) * p_src_pitch, uint64_t(p_width) * rd_size);
		}
		return;
	}
	ERR_FAIL_COND_MSG(!WebGPUTextureConversion::convert(_conversion_format(tex->format), _conversion_format(tex->rd_format),
							  p_src, p_src_pitch, p_dst, p_dst_pitch, p_width, p_height),
			"WebGPU: unsupported texture readback conversion or invalid row pitch.");
}

void RenderingDeviceDriverWebGPU::texture_upload_convert(TextureID p_texture,
		const uint8_t *p_src, uint32_t p_src_pitch,
		uint8_t *p_dst, uint32_t p_dst_pitch,
		uint32_t p_width, uint32_t p_height) {
	WGTexture *tex = (WGTexture *)p_texture.id;
	ERR_FAIL_NULL(tex);
	const uint32_t gpu_size = wgpu_format_pixel_size(tex->format);
	const uint32_t rd_size = get_image_format_pixel_size(tex->rd_format);
	if (gpu_size == rd_size) {
		for (uint32_t y = 0; y < p_height; y++) {
			memcpy(p_dst + uint64_t(y) * p_dst_pitch, p_src + uint64_t(y) * p_src_pitch, uint64_t(p_width) * rd_size);
		}
		return;
	}
	ERR_FAIL_COND_MSG(!WebGPUTextureConversion::convert(_conversion_format(tex->rd_format), _conversion_format(tex->format),
							  p_src, p_src_pitch, p_dst, p_dst_pitch, p_width, p_height),
			"WebGPU: unsupported texture upload conversion or invalid row pitch.");
}

// =============================================================================
// ASYNC BUFFER READBACK (WebGPU-specific)
// =============================================================================

void RenderingDeviceDriverWebGPU::_readback_map_cb(WGPUMapAsyncStatus p_status, WGPUStringView p_message, void *p_userdata1, void *p_userdata2) {
	ReadbackEntry *entry = (ReadbackEntry *)p_userdata1;
	if (!entry) {
		return;
	}

	// Source was freed while the async map was in flight. Clean up the
	// orphaned entry that was kept alive specifically for this callback.
	if (entry->cancelled) {
		if (entry->staging) {
			if (p_status == WGPUMapAsyncStatus_Success) {
				wgpuBufferUnmap(entry->staging);
			}
			wgpuBufferDestroy(entry->staging); // See buffer_free: released-only buffers wait on a GC that never runs.
			wgpuBufferRelease(entry->staging);
		}
		if (entry->shadow) {
			memfree(entry->shadow);
		}
		memdelete(entry);
		return;
	}

	if (!entry->staging) {
		return;
	}

	if (p_status == WGPUMapAsyncStatus_Success) {
		const void *mapped = wgpuBufferGetConstMappedRange(entry->staging, 0, entry->size);
		if (mapped && entry->shadow) {
			memcpy(entry->shadow, mapped, entry->size);
			entry->has_data = true;
		}
		wgpuBufferUnmap(entry->staging);
	}
	entry->map_pending = false;
	entry->map_complete = true;
}

void RenderingDeviceDriverWebGPU::_wait_for_map(WGPUFuture p_future) {
#ifndef __EMSCRIPTEN__
	WGPUInstance inst = context_driver ? context_driver->get_instance() : nullptr;
	ERR_FAIL_NULL(inst);
	WGPUFutureWaitInfo wait_info = WGPU_FUTURE_WAIT_INFO_INIT;
	wait_info.future = p_future;
	WGPUWaitStatus status = wgpuInstanceWaitAny(inst, 1, &wait_info, UINT64_MAX);
	ERR_FAIL_COND_MSG(status != WGPUWaitStatus_Success || !wait_info.completed,
			"WebGPU: Failed waiting for a readback map.");
#endif
}

bool RenderingDeviceDriverWebGPU::buffer_get_data_direct(BufferID p_buffer, uint64_t p_offset, uint64_t p_size, Vector<uint8_t> &r_data) {
#ifndef __EMSCRIPTEN__
	// Native Dawn can wait, so it takes RenderingDevice's ordinary path, as the other drivers
	// do: a copy through the draw graph, a flush and stall, then buffer_map, which waits for
	// the map. The frame-deferred cache below is the browser's, which cannot block: its first
	// read returns nothing and later ones the previous request's snapshot.
	return false;
#else
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL_V(buf, false);

	uint64_t key = (uint64_t)(uintptr_t)buf;
	ReadbackEntry *entry = nullptr;

	if (_readback_cache.has(key)) {
		entry = _readback_cache[key];
	}

	// If we have completed readback data from a previous frame, return it.
	if (entry && entry->has_data && entry->map_complete) {
		r_data.resize(p_size);
		memcpy(r_data.ptrw(), entry->shadow + p_offset, p_size);

		// Initiate a new readback for this frame's data.
		entry->map_complete = false;
		entry->map_pending = true;
		// Copy GPU buffer → persistent staging buffer. Pending staged uploads
		// must land first or the readback snapshots stale contents.
		_flush_pending_staging_uploads();
		WGPUCommandEncoderDescriptor enc_desc = {};
		WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, &enc_desc);
		wgpuCommandEncoderCopyBufferToBuffer(encoder, buf->handle, 0, entry->staging, 0, entry->size);
		WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(encoder, nullptr);
		wgpuQueueSubmit(queue, 1, &cmd);
		wgpuCommandBufferRelease(cmd);
		wgpuCommandEncoderRelease(encoder);

		// Initiate async map for next readback.
		WGPUBufferMapCallbackInfo cb = {};
		cb.mode = WGPUCallbackMode_AllowSpontaneous;
		cb.callback = _readback_map_cb;
		cb.userdata1 = entry;
		wgpuBufferMapAsync(entry->staging, WGPUMapMode_Read, 0, entry->size, cb);

		return true;
	}

	// First call for this buffer, or readback not yet complete.
	// Create persistent staging buffer and initiate first readback.
	if (!entry) {
		entry = memnew(ReadbackEntry);
		entry->size = buf->size;
		entry->shadow = (uint8_t *)memalloc(buf->size);
		memset(entry->shadow, 0, buf->size);

		// Create persistent staging buffer with CopyDst + MapRead.
		WGPUBufferDescriptor desc = {};
		desc.size = (buf->size + 3) & ~3ULL;
		desc.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
		entry->staging = wgpuDeviceCreateBuffer(device, &desc);
		if (!entry->staging) {
			memfree(entry->shadow);
			memdelete(entry);
			ERR_FAIL_V_MSG(false, "WebGPU: buffer_get_data_direct: failed to create staging buffer.");
		}
		entry->map_complete = false;
		entry->has_data = false;

		_readback_cache[key] = entry;
	}

	if (!entry->map_complete && !entry->map_pending) {
		// Copy GPU buffer → persistent staging buffer. Pending staged uploads
		// must land first or the readback snapshots stale contents.
		entry->map_pending = true;
		_flush_pending_staging_uploads();
		WGPUCommandEncoderDescriptor enc_desc = {};
		WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, &enc_desc);
		wgpuCommandEncoderCopyBufferToBuffer(encoder, buf->handle, 0, entry->staging, 0, entry->size);
		WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(encoder, nullptr);
		wgpuQueueSubmit(queue, 1, &cmd);
		wgpuCommandBufferRelease(cmd);
		wgpuCommandEncoderRelease(encoder);

		// Initiate async map.
		WGPUBufferMapCallbackInfo cb = {};
		cb.mode = WGPUCallbackMode_AllowSpontaneous;
		cb.callback = _readback_map_cb;
		cb.userdata1 = entry;
		wgpuBufferMapAsync(entry->staging, WGPUMapMode_Read, 0, entry->size, cb);
	}

	// Return previous frame's data if available, otherwise signal "not ready"
	// by returning empty data (false → caller sees failure, not misleading zeros).
	if (entry->has_data) {
		r_data.resize(p_size);
		memcpy(r_data.ptrw(), entry->shadow + p_offset, p_size);
		return true;
	} else {
		r_data.clear();
		return false; // Not ready — data will be available next frame.
	}
#endif
}

WGPUBufferUsage RenderingDeviceDriverWebGPU::_buffer_usage_to_wgpu(BitField<BufferUsageBits> p_usage) const {
	WGPUBufferUsage flags = 0;
	if (p_usage.has_flag(BUFFER_USAGE_TRANSFER_FROM_BIT)) {
		flags |= WGPUBufferUsage_CopySrc;
	}
	if (p_usage.has_flag(BUFFER_USAGE_TRANSFER_TO_BIT)) {
		flags |= WGPUBufferUsage_CopyDst;
	}
	if (p_usage.has_flag(BUFFER_USAGE_UNIFORM_BIT)) {
		flags |= WGPUBufferUsage_Uniform;
	}
	if (p_usage.has_flag(BUFFER_USAGE_STORAGE_BIT) || p_usage.has_flag(BUFFER_USAGE_TEXEL_BIT)) {
		flags |= WGPUBufferUsage_Storage;
	}
	if (p_usage.has_flag(BUFFER_USAGE_INDEX_BIT)) {
		flags |= WGPUBufferUsage_Index;
	}
	if (p_usage.has_flag(BUFFER_USAGE_VERTEX_BIT)) {
		flags |= WGPUBufferUsage_Vertex;
	}
	if (p_usage.has_flag(BUFFER_USAGE_INDIRECT_BIT)) {
		flags |= WGPUBufferUsage_Indirect;
	}
	return flags;
}

// =============================================================================
// TEXTURES
// =============================================================================

// Returns the sRGB counterpart format for view compatibility, or Undefined if none.
static WGPUTextureFormat _get_srgb_view_format(WGPUTextureFormat p_format) {
	switch (p_format) {
		case WGPUTextureFormat_RGBA8Unorm:
			return WGPUTextureFormat_RGBA8UnormSrgb;
		case WGPUTextureFormat_RGBA8UnormSrgb:
			return WGPUTextureFormat_RGBA8Unorm;
		case WGPUTextureFormat_BGRA8Unorm:
			return WGPUTextureFormat_BGRA8UnormSrgb;
		case WGPUTextureFormat_BGRA8UnormSrgb:
			return WGPUTextureFormat_BGRA8Unorm;
		case WGPUTextureFormat_BC1RGBAUnorm:
			return WGPUTextureFormat_BC1RGBAUnormSrgb;
		case WGPUTextureFormat_BC1RGBAUnormSrgb:
			return WGPUTextureFormat_BC1RGBAUnorm;
		case WGPUTextureFormat_BC2RGBAUnorm:
			return WGPUTextureFormat_BC2RGBAUnormSrgb;
		case WGPUTextureFormat_BC2RGBAUnormSrgb:
			return WGPUTextureFormat_BC2RGBAUnorm;
		case WGPUTextureFormat_BC3RGBAUnorm:
			return WGPUTextureFormat_BC3RGBAUnormSrgb;
		case WGPUTextureFormat_BC3RGBAUnormSrgb:
			return WGPUTextureFormat_BC3RGBAUnorm;
		case WGPUTextureFormat_ETC2RGB8Unorm:
			return WGPUTextureFormat_ETC2RGB8UnormSrgb;
		case WGPUTextureFormat_ETC2RGB8UnormSrgb:
			return WGPUTextureFormat_ETC2RGB8Unorm;
		case WGPUTextureFormat_ETC2RGB8A1Unorm:
			return WGPUTextureFormat_ETC2RGB8A1UnormSrgb;
		case WGPUTextureFormat_ETC2RGB8A1UnormSrgb:
			return WGPUTextureFormat_ETC2RGB8A1Unorm;
		case WGPUTextureFormat_ETC2RGBA8Unorm:
			return WGPUTextureFormat_ETC2RGBA8UnormSrgb;
		case WGPUTextureFormat_ETC2RGBA8UnormSrgb:
			return WGPUTextureFormat_ETC2RGBA8Unorm;
		default:
			return WGPUTextureFormat_Undefined;
	}
}

bool RenderingDeviceDriverWebGPU::_supports_rw_storage_format(WGPUTextureFormat p_format) const {
	if (!has_rw_storage_textures) {
		return false;
	}
	// The WGSL language feature does not grant read-write access to every
	// storage format. Core WebGPU has R32; tier 2 adds this specific subset.
	switch (p_format) {
		case WGPUTextureFormat_R32Float:
		case WGPUTextureFormat_R32Uint:
		case WGPUTextureFormat_R32Sint:
			return true;
		case WGPUTextureFormat_R8Unorm:
		case WGPUTextureFormat_R8Uint:
		case WGPUTextureFormat_R8Sint:
		case WGPUTextureFormat_R16Float:
		case WGPUTextureFormat_R16Uint:
		case WGPUTextureFormat_R16Sint:
		case WGPUTextureFormat_RGBA8Unorm:
		case WGPUTextureFormat_RGBA8Uint:
		case WGPUTextureFormat_RGBA8Sint:
		case WGPUTextureFormat_RGBA16Float:
		case WGPUTextureFormat_RGBA16Uint:
		case WGPUTextureFormat_RGBA16Sint:
		case WGPUTextureFormat_RGBA32Float:
		case WGPUTextureFormat_RGBA32Uint:
		case WGPUTextureFormat_RGBA32Sint:
			return has_texture_formats_tier2;
		default:
			return false;
	}
}

RDD::TextureSamples RenderingDeviceDriverWebGPU::texture_get_nearest_supported_samples(const TextureFormat &p_format) {
	// Same mapping as _wgpu_sample_count() and API_TRAIT_SUPPORTED_TEXTURE_SAMPLE_COUNTS,
	// so RenderingDevice, the attachments and the pipelines agree on the count.
	return p_format.samples == TEXTURE_SAMPLES_1 ? TEXTURE_SAMPLES_1 : TEXTURE_SAMPLES_4;
}

RDD::TextureID RenderingDeviceDriverWebGPU::texture_create(const TextureFormat &p_format, const TextureView &p_view) {
	WGTexture *tex = new WGTexture();

	tex->format = _data_format_to_wgpu(p_format.format);
	tex->rd_format = p_format.format;
	tex->dimension = _texture_type_to_dimension(p_format.texture_type);
	tex->view_dimension = _texture_type_to_view_dimension(p_format.texture_type);
	tex->width = p_format.width;
	tex->height = p_format.height;
	tex->depth = p_format.depth;
	tex->mipmaps = p_format.mipmaps;
	tex->layers = p_format.array_layers;
	tex->sample_count = _wgpu_sample_count((uint32_t)p_format.samples);
	tex->usage = _texture_usage_to_wgpu(p_format.usage_bits);

	// WebGPU does not support R8/RG8/R16/RG16 as storage texel formats.
	// Upgrade to 32-bit equivalents when storage binding is needed.
	if (tex->usage & WGPUTextureUsage_StorageBinding) {
		tex->format = _promote_storage_format(tex->format);
		// When readonly-and-readwrite-storage-textures is unavailable, read and
		// read_write storage textures are converted to sampled textures in the
		// shader. We need CopySrc (for read_write shadow copies) and
		// TextureBinding (so the texture can be bound as a sampled texture
		// for read-only storage textures converted to texture_2d).
		if (!_supports_rw_storage_format(tex->format)) {
			tex->usage |= WGPUTextureUsage_CopySrc | WGPUTextureUsage_TextureBinding;
		}
	}

	// When float32-filterable is not supported (e.g. Adreno GPU), float32
	// textures cannot use linear filtering and get substituted with blank
	// fallbacks at bind time, losing all data.  Downgrade to float16 which
	// is universally filterable and preserves the data with sufficient
	// precision.  Only target textures that are not storage/render-attachment/
	// multisampled (those need exact format matching with compute shaders).
	if (!float32_filterable_supported &&
			!(tex->usage & WGPUTextureUsage_StorageBinding) &&
			!(tex->usage & WGPUTextureUsage_RenderAttachment) &&
			tex->sample_count == 1) {
		if (tex->format == WGPUTextureFormat_RGBA32Float) {
			tex->format = WGPUTextureFormat_RGBA16Float;
			WEBGPU_DIAG({ console.log('[F32-DOWNGRADE] RGBA32Float→RGBA16Float size=' + $0 + 'x' + $1 + ' usage=0x' + ($2).toString(16)); }, (int)tex->width, (int)tex->height, (int)tex->usage);
		} else if (tex->format == WGPUTextureFormat_RG32Float) {
			tex->format = WGPUTextureFormat_RG16Float;
			WEBGPU_DIAG({ console.log('[F32-DOWNGRADE] RG32Float→RG16Float size=' + $0 + 'x' + $1 + ' usage=0x' + ($2).toString(16)); }, (int)tex->width, (int)tex->height, (int)tex->usage);
		} else if (tex->format == WGPUTextureFormat_R32Float) {
			tex->format = WGPUTextureFormat_R16Float;
			WEBGPU_DIAG({ console.log('[F32-DOWNGRADE] R32Float→R16Float size=' + $0 + 'x' + $1 + ' usage=0x' + ($2).toString(16)); }, (int)tex->width, (int)tex->height, (int)tex->usage);
		}
	}

	// WebGPU has no texture component swizzle (unlike Vulkan's VkComponentSwizzle).
	// Textures with non-identity swizzles (e.g., R8 with R→all broadcast) must be
	// handled at a higher level. The driver stores the swizzle for potential future
	// use but does NOT promote the format (Godot's upload data wouldn't match).
	// See: servers/rendering/renderer_rd/storage_rd/texture_storage.cpp which
	// handles swizzle emulation for backends that don't support it natively.

	WGPUTextureDescriptor desc = {};
	desc.dimension = tex->dimension;
	desc.format = tex->format;
	desc.size.width = tex->width;
	desc.size.height = tex->height;
	desc.size.depthOrArrayLayers = (tex->dimension == WGPUTextureDimension_3D) ? tex->depth : tex->layers;
	desc.mipLevelCount = tex->mipmaps;
	desc.sampleCount = tex->sample_count;
	desc.usage = tex->usage;

	// Allow reinterpretation between sRGB and linear variants via texture views.
	// sRGB viewFormats are incompatible with StorageBinding in WebGPU/Dawn,
	// so skip adding them for storage textures.
	WGPUTextureFormat srgb_compat = _get_srgb_view_format(tex->format);
	if (srgb_compat != WGPUTextureFormat_Undefined && !(tex->usage & WGPUTextureUsage_StorageBinding)) {
		desc.viewFormatCount = 1;
		desc.viewFormats = &srgb_compat;
	}

	// Set a fallback label in the descriptor BEFORE creation so Dawn's error
	// formatter picks it up — Chrome/Dawn uses descriptor.label at creation time
	// for error messages, NOT the mutable GPUObjectBase.label property that
	// wgpuTextureSetLabel updates. Includes a monotonic counter so separate
	// allocations with identical dimensions are distinguishable in the logs.
	static uint32_t _tex_create_counter = 0;
	uint32_t _tex_id = _tex_create_counter++;
	char _tex_fallback[128];
	snprintf(_tex_fallback, sizeof(_tex_fallback), "unnamed#%u %ux%ux%u mip%u fmt%d usage0x%x",
			_tex_id, tex->width, tex->height, tex->layers, tex->mipmaps, (int)tex->format, (unsigned)tex->usage);
	desc.label = { _tex_fallback, WGPU_STRLEN };

	tex->handle = wgpuDeviceCreateTexture(device, &desc);
	if (tex->handle == nullptr) {
		delete tex;
		ERR_FAIL_V(TextureID());
	}
	tex->view_source = tex->handle; // Always the owning WGPUTexture; inherited by shared/sliced textures.
	tex->debug_create_id = _tex_id;

	// Create default view.
	WGPUTextureViewDescriptor view_desc = {};
	view_desc.format = tex->format;
	view_desc.dimension = tex->view_dimension;
	view_desc.baseMipLevel = 0;
	view_desc.mipLevelCount = tex->mipmaps;
	view_desc.baseArrayLayer = 0;
	view_desc.arrayLayerCount = tex->layers;
	view_desc.aspect = WGPUTextureAspect_All;

	tex->default_view = wgpuTextureCreateView(tex->handle, &view_desc);
	if (tex->default_view == nullptr) {
		wgpuTextureRelease(tex->handle);
		delete tex;
		ERR_FAIL_V_MSG(TextureID(), "WebGPU: wgpuTextureCreateView failed for default view.");
	}

	return TextureID(tex);
}

RDD::TextureID RenderingDeviceDriverWebGPU::texture_create_from_extension(uint64_t p_native_texture, TextureType p_type, DataFormat p_format, uint32_t p_array_layers, bool p_depth_stencil, uint32_t p_mipmaps) {
	// Not supported on web platform.
	ERR_FAIL_V_MSG(TextureID(), "WebGPU: texture_create_from_extension not supported.");
}

// Returns true if the format is an sRGB variant.
static bool _is_srgb_format(WGPUTextureFormat p_format) {
	switch (p_format) {
		case WGPUTextureFormat_RGBA8UnormSrgb:
		case WGPUTextureFormat_BGRA8UnormSrgb:
		case WGPUTextureFormat_BC1RGBAUnormSrgb:
		case WGPUTextureFormat_BC2RGBAUnormSrgb:
		case WGPUTextureFormat_BC3RGBAUnormSrgb:
		case WGPUTextureFormat_ETC2RGB8UnormSrgb:
		case WGPUTextureFormat_ETC2RGB8A1UnormSrgb:
		case WGPUTextureFormat_ETC2RGBA8UnormSrgb:
			return true;
		default:
			return false;
	}
}

RDD::TextureID RenderingDeviceDriverWebGPU::texture_create_shared(TextureID p_original_texture, const TextureView &p_view) {
	WGTexture *orig = (WGTexture *)(p_original_texture.id);
	ERR_FAIL_NULL_V(orig, TextureID());

	WGTexture *tex = new WGTexture();
	*tex = *orig; // Copy base properties.

	// Create a new view with potentially different format.
	WGPUTextureViewDescriptor view_desc = {};
	if (p_view.format != DATA_FORMAT_MAX) {
		view_desc.format = _data_format_to_wgpu(p_view.format);
		if (orig->usage & WGPUTextureUsage_StorageBinding) {
			view_desc.format = _promote_storage_format(view_desc.format);
		}
		tex->format = view_desc.format;
		tex->rd_format = p_view.format;
	} else {
		view_desc.format = orig->format;
	}
	view_desc.dimension = tex->view_dimension;
	view_desc.baseMipLevel = 0;
	view_desc.mipLevelCount = tex->mipmaps;
	view_desc.baseArrayLayer = 0;
	view_desc.arrayLayerCount = tex->layers;
	view_desc.aspect = WGPUTextureAspect_All;

	// sRGB formats are incompatible with StorageBinding in WebGPU.
	// If creating an sRGB view of a storage texture, fall back to linear format.
	if (_is_srgb_format(view_desc.format) && (orig->usage & WGPUTextureUsage_StorageBinding)) {
		view_desc.format = orig->format;
		tex->format = orig->format;
	}

	// view_source was already inherited from orig via *tex = *orig.
	if (tex->view_source == nullptr) {
		delete tex;
		ERR_FAIL_V_MSG(TextureID(), "WebGPU: texture_create_shared: original texture has no GPU handle (view_source is null).");
	}
	tex->default_view = wgpuTextureCreateView(tex->view_source, &view_desc);
	if (tex->default_view == nullptr) {
		delete tex;
		ERR_FAIL_V_MSG(TextureID(), "WebGPU: wgpuTextureCreateView failed for shared texture view.");
	}
	tex->handle = nullptr; // Shared texture does not own the WGPUTexture.

	return TextureID(tex);
}

RDD::TextureID RenderingDeviceDriverWebGPU::texture_create_shared_from_slice(TextureID p_original_texture, const TextureView &p_view, TextureSliceType p_slice_type, uint32_t p_layer, uint32_t p_layers, uint32_t p_mipmap, uint32_t p_mipmaps) {
	WGTexture *orig = (WGTexture *)(p_original_texture.id);
	ERR_FAIL_NULL_V(orig, TextureID());

	WGTexture *tex = new WGTexture();
	*tex = *orig;

	WGPUTextureViewDescriptor view_desc = {};
	view_desc.format = (p_view.format != DATA_FORMAT_MAX) ? _data_format_to_wgpu(p_view.format) : orig->format;
	if (orig->usage & WGPUTextureUsage_StorageBinding) {
		view_desc.format = _promote_storage_format(view_desc.format);
	}
	tex->format = view_desc.format;
	if (p_view.format != DATA_FORMAT_MAX) {
		tex->rd_format = p_view.format;
	}
	view_desc.baseMipLevel = p_mipmap;
	view_desc.mipLevelCount = p_mipmaps;
	view_desc.baseArrayLayer = p_layer;
	view_desc.arrayLayerCount = p_layers;
	view_desc.aspect = WGPUTextureAspect_All;

	switch (p_slice_type) {
		case TEXTURE_SLICE_2D:
			view_desc.dimension = WGPUTextureViewDimension_2D;
			break;
		case TEXTURE_SLICE_CUBEMAP:
			view_desc.dimension = WGPUTextureViewDimension_Cube;
			break;
		case TEXTURE_SLICE_3D:
			view_desc.dimension = WGPUTextureViewDimension_3D;
			break;
		case TEXTURE_SLICE_2D_ARRAY:
			view_desc.dimension = WGPUTextureViewDimension_2DArray;
			break;
		default:
			view_desc.dimension = orig->view_dimension;
			break;
	}

	// view_source was already inherited from orig via *tex = *orig.
	if (tex->view_source == nullptr) {
		delete tex;
		ERR_FAIL_V_MSG(TextureID(), "WebGPU: texture_create_shared_from_slice: original texture has no GPU handle (view_source is null).");
	}

	// sRGB formats are incompatible with StorageBinding in WebGPU.
	// Fall back to the parent's linear format if sRGB is requested on a storage texture.
	if (_is_srgb_format(view_desc.format) && (orig->usage & WGPUTextureUsage_StorageBinding)) {
		view_desc.format = orig->format;
		tex->format = orig->format;
	}

	tex->default_view = wgpuTextureCreateView(tex->view_source, &view_desc);
	if (tex->default_view == nullptr) {
		delete tex;
		ERR_FAIL_V_MSG(TextureID(), "WebGPU: wgpuTextureCreateView failed for sliced texture view.");
	}
	tex->handle = nullptr;
	tex->layers = p_layers;
	tex->mipmaps = p_mipmaps;

	// Update slice-specific metadata so downstream code (uniform set creation,
	// dimension fixups, allocation queries, subresource tracking) sees the
	// correct subresource instead of the parent's full extent.
	//
	// Bug this fixes: without this, tex->view_dimension still says 2DArray
	// (inherited from parent), so uniform_set_create's SAMPLER_WITH_TEXTURE
	// fixup thinks the slice doesn't match shader-expected 2D and re-creates
	// a view from view_source with baseMipLevel=0/baseArrayLayer=0 — i.e.
	// ignoring the slice and sampling the parent's mip 0 layer 0.
	tex->view_dimension = view_desc.dimension;

	// Track the slice's base offset into the parent, so future dimension
	// fixups can create correct subresource views rather than resetting to 0.
	tex->base_mipmap = p_mipmap;
	tex->base_layer = p_layer;

	// Update width/height to the mip level's extent so allocation-size and
	// similar queries return values for the actual subresource.
	for (uint32_t m = 0; m < p_mipmap; m++) {
		tex->width = MAX(1u, tex->width >> 1);
		tex->height = MAX(1u, tex->height >> 1);
		if (tex->depth > 1) {
			tex->depth = MAX(1u, tex->depth >> 1);
		}
	}

	return TextureID(tex);
}

void RenderingDeviceDriverWebGPU::texture_free(TextureID p_texture) {
	WGTexture *tex = (WGTexture *)(p_texture.id);
	ERR_FAIL_NULL(tex);

	// Drop any readback-cache entries keyed on this texture before its
	// pointer can be recycled by a future allocation. The cache key is
	// (uintptr_t)tex ^ (layer << 48) — see texture_get_data — so we mask
	// the high 16 bits when comparing to match across all layers.
	// If an async map is still in flight (!map_complete), we can't free the
	// entry here — the callback holds a pointer to it. Instead, mark it
	// cancelled; the callback will release the staging buffer/shadow and
	// delete the entry when it fires.
	{
		const uint64_t LAYER_MASK = 0xFFFF000000000000ULL;
		const uint64_t base = (uint64_t)(uintptr_t)tex;
		LocalVector<uint64_t> to_remove;
		for (KeyValue<uint64_t, ReadbackEntry *> &kv : _readback_cache) {
			if ((kv.key & ~LAYER_MASK) == (base & ~LAYER_MASK)) {
				ReadbackEntry *entry = kv.value;
				if (!entry->map_complete) {
					// Async map still in flight — let the callback clean up.
					entry->cancelled = true;
				} else {
					if (entry->staging) {
						wgpuBufferDestroy(entry->staging); // See buffer_free: released-only buffers wait on a GC that never runs.
						wgpuBufferRelease(entry->staging);
					}
					if (entry->shadow) {
						memfree(entry->shadow);
					}
					memdelete(entry);
				}
				to_remove.push_back(kv.key);
			}
		}
		for (uint64_t k : to_remove) {
			_readback_cache.erase(k);
		}
	}

	if (tex->default_view) {
		wgpuTextureViewRelease(tex->default_view);
	}
	if (tex->handle && !tex->is_from_swap_chain) {
		// Destroy, don't just release — same GC-never-runs story as
		// buffer_free, and textures are the big allocations. Only owners
		// reach this branch: shared views carry handle == nullptr.
		wgpuTextureDestroy(tex->handle);
		wgpuTextureRelease(tex->handle);
	}
	delete tex;
}

uint64_t RenderingDeviceDriverWebGPU::texture_get_allocation_size(TextureID p_texture) {
	WGTexture *tex = (WGTexture *)(p_texture.id);
	ERR_FAIL_NULL_V(tex, 0);
	// Use Godot's format-aware helper (handles compressed block sizes, mipmaps,
	// and per-format bpp). Fall back to a conservative bpp=4 estimate when the
	// rd_format wasn't stored (shared/sliced views, etc.).
	if (tex->rd_format != DATA_FORMAT_MAX) {
		uint64_t layer_size = get_image_format_required_size(tex->rd_format, tex->width, tex->height, tex->depth, tex->mipmaps);
		return layer_size * tex->layers;
	}
	return (uint64_t)tex->width * tex->height * tex->depth * tex->layers * 4;
}

void RenderingDeviceDriverWebGPU::texture_get_copyable_layout(TextureID p_texture, const TextureSubresource &p_subresource, TextureCopyableLayout *r_layout) {
	WGTexture *tex = (WGTexture *)(p_texture.id);
	ERR_FAIL_NULL(tex);
	ERR_FAIL_NULL(r_layout);

	uint32_t mip_width = MAX(1u, tex->width >> p_subresource.mipmap);
	uint32_t mip_height = MAX(1u, tex->height >> p_subresource.mipmap);
	uint32_t row_bytes = 0;
	uint32_t rows_for_size = mip_height;

	if (tex->rd_format != DATA_FORMAT_MAX) {
		// Compressed formats (BCn / ETC2 / ASTC) pack their data in fixed-size
		// blocks. Row pitch is (blocks_wide * block_byte_size) and "height" is
		// measured in blocks for the copy layout.
		uint32_t block_w = 1, block_h = 1;
		get_compressed_image_format_block_dimensions(tex->rd_format, block_w, block_h);
		if (block_w > 1 || block_h > 1) {
			uint32_t block_byte_size = get_compressed_image_format_block_byte_size(tex->rd_format);
			uint32_t blocks_wide = (mip_width + block_w - 1) / block_w;
			uint32_t blocks_tall = (mip_height + block_h - 1) / block_h;
			row_bytes = blocks_wide * block_byte_size;
			rows_for_size = blocks_tall;
		} else {
			// Use the actual GPU format's pixel size, not the original rd_format.
			// R8/RG8/R16/RG16 textures with STORAGE usage are promoted to 32-bit
			// equivalents (e.g. R8Unorm → R32Float), so the GPU-side bpp differs.
			row_bytes = mip_width * wgpu_format_pixel_size(tex->format);
		}
	} else {
		row_bytes = mip_width * 4; // Conservative fallback.
	}

	// WebGPU requires 256-byte row alignment for buffer <-> texture copies.
	r_layout->row_pitch = ((row_bytes + 255) / 256) * 256;
	r_layout->size = (uint64_t)r_layout->row_pitch * rows_for_size;
}

Vector<uint8_t> RenderingDeviceDriverWebGPU::texture_get_data(TextureID p_texture, uint32_t p_layer) {
	WGTexture *tex = (WGTexture *)(p_texture.id);
	ERR_FAIL_NULL_V(tex, Vector<uint8_t>());

	// In the browser: the same frame-deferred readback pattern as buffer_get_data_direct.
	// First call: copy texture → staging buffer, initiate async map, return empty.
	// Subsequent calls: return cached data from completed async map.
	// Native Dawn copies, maps and waits in the one call instead (see below).

	uint64_t key = (uint64_t)(uintptr_t)tex ^ ((uint64_t)p_layer << 48);
	ReadbackEntry *entry = nullptr;

	if (_readback_cache.has(key)) {
		entry = _readback_cache[key];
	}

	// A texture read returns the view's complete mip chain and 3D depth, in
	// Godot's tightly packed format. Stage all subresources in one buffer/map.
	uint32_t block_w = 1, block_h = 1;
	uint32_t rd_bpp = 4;
	if (tex->rd_format != DATA_FORMAT_MAX) {
		get_compressed_image_format_block_dimensions(tex->rd_format, block_w, block_h);
		rd_bpp = get_image_format_pixel_size(tex->rd_format);
	}
	const bool compressed = block_w > 1 || block_h > 1;
	const uint32_t block_bytes = compressed ? get_compressed_image_format_block_byte_size(tex->rd_format) : 0;
	const uint32_t gpu_bpp = compressed ? 0 : wgpu_format_pixel_size(tex->format);
	ERR_FAIL_COND_V(!compressed && (!rd_bpp || !gpu_bpp), Vector<uint8_t>());

	struct ReadbackMip {
		uint32_t width, height, depth, rows, row_pitch, tight_row_pitch;
		uint64_t staging_offset, output_offset;
	};
	LocalVector<ReadbackMip> mips;
	uint64_t buffer_size = 0;
	uint64_t output_size = 0;
	for (uint32_t mip = 0; mip < tex->mipmaps; mip++) {
		ReadbackMip layout;
		layout.width = MAX(1u, tex->width >> mip);
		layout.height = MAX(1u, tex->height >> mip);
		layout.depth = MAX(1u, tex->depth >> mip);
		layout.rows = (layout.height + block_h - 1) / block_h;
		const uint32_t blocks_wide = (layout.width + block_w - 1) / block_w;
		const uint32_t gpu_row_bytes = compressed ? blocks_wide * block_bytes : layout.width * gpu_bpp;
		layout.row_pitch = (gpu_row_bytes + 255) & ~255u;
		layout.tight_row_pitch = compressed ? blocks_wide * block_bytes : layout.width * rd_bpp;
		layout.staging_offset = buffer_size;
		layout.output_offset = output_size;
		buffer_size += uint64_t(layout.row_pitch) * layout.rows * layout.depth;
		output_size += uint64_t(layout.tight_row_pitch) * layout.rows * layout.depth;
		mips.push_back(layout);
	}
	ERR_FAIL_COND_V(buffer_size == 0 || buffer_size > device_limits.maxBufferSize || output_size > INT32_MAX, Vector<uint8_t>());

	// Convert promoted formats per depth plane, or remove block-row padding.
	auto deliver = [&](ReadbackEntry *p_entry) {
		Vector<uint8_t> result;
		result.resize(output_size);
		for (const ReadbackMip &mip : mips) {
			const uint8_t *src = p_entry->shadow + mip.staging_offset;
			uint8_t *dst = result.ptrw() + mip.output_offset;
			if (!compressed && gpu_bpp != rd_bpp) {
				for (uint32_t z = 0; z < mip.depth; z++) {
					texture_readback_convert(p_texture, src + uint64_t(z) * mip.row_pitch * mip.rows, mip.row_pitch,
							dst + uint64_t(z) * mip.tight_row_pitch * mip.rows, mip.tight_row_pitch, mip.width, mip.height);
				}
			} else {
				for (uint32_t row = 0; row < mip.rows * mip.depth; row++) {
					memcpy(dst + uint64_t(row) * mip.tight_row_pitch, src + uint64_t(row) * mip.row_pitch, mip.tight_row_pitch);
				}
			}
		}
		p_entry->has_data = false;
		return result;
	};

#ifndef __EMSCRIPTEN__
	// Native Dawn can wait, so a read is synchronous and current, as on the other drivers:
	// RenderingDevice has flushed and stalled, and below the texture is copied, mapped and
	// waited for, and this call's pixels come back. The frame-deferred cache that follows is
	// the browser's, which cannot block inside a frame: natively it returned nothing on a
	// first read (the blank frames of the capture rigs) and an earlier request's pixels after.
	// So: land any read left in flight, never hand back its pixels, and take a fresh one.
	if (entry && entry->map_pending) {
		_wait_for_map(entry->map_future);
	}
	if (entry) {
		entry->has_data = false;
	}
#endif

	// If a readback is in flight, deliver pending callbacks and then probe the
	// buffer's map state directly. emdawnwebgpu may have completed the map at
	// the JS level even though the C callback hasn't been delivered yet (same
	// trick as buffer_map). If mapped, copy data into shadow and mark complete.
	if (entry && !entry->map_complete && entry->map_pending) {
		WGPUInstance inst = context_driver ? context_driver->get_instance() : nullptr;
		if (inst) {
			wgpuInstanceProcessEvents(inst);
		}
		if (!entry->map_complete) {
			WGPUBufferMapState state = wgpuBufferGetMapState(entry->staging);
			if (state == WGPUBufferMapState_Mapped) {
				const void *mapped = wgpuBufferGetConstMappedRange(entry->staging, 0, entry->size);
				if (mapped && entry->shadow) {
					memcpy(entry->shadow, mapped, entry->size);
					entry->has_data = true;
				}
				wgpuBufferUnmap(entry->staging);
				entry->map_pending = false;
				entry->map_complete = true;
			}
		}
	}

	// Return cached data if previous readback completed.
	if (entry && entry->has_data && entry->map_complete) {
		// Mark consumed; do NOT auto-requeue. Each top-level call (e.g.
		// viewport.get_texture().get_image()) should reflect GPU state at call
		// time, not the previous call's snapshot. The next call to
		// texture_get_data falls through to the queue-fresh-copy path below.
		// For continuous readback the caller can simply call again next frame
		// and will get a fresh capture (one-frame extra latency, but always
		// current). Earlier streaming-style auto-requeue here caused
		// scroll-screenshot to show t_(n-1) on subsequent scrolls because the
		// post-Path-A copy snapshotted the *post-scroll* frame, not the next
		// pre-scroll frame.
		return deliver(entry);
	}

	// First call — create staging buffer and initiate readback.
	if (!entry) {
		entry = memnew(ReadbackEntry);
		entry->size = buffer_size;
		entry->shadow = (uint8_t *)memalloc(buffer_size);
		memset(entry->shadow, 0, buffer_size);

		WGPUBufferDescriptor desc = {};
		desc.size = (buffer_size + 3) & ~3ULL;
		desc.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
		entry->staging = wgpuDeviceCreateBuffer(device, &desc);
		if (!entry->staging) {
			memfree(entry->shadow);
			memdelete(entry);
			ERR_FAIL_V_MSG(Vector<uint8_t>(), "WebGPU: texture_get_data: failed to create staging buffer.");
		}
		entry->map_complete = false;
		entry->has_data = false;

		_readback_cache[key] = entry;
	} else if (!entry->map_complete) {
		// Readback in flight from a previous call. Don't queue another copy /
		// mapAsync — wgpuBufferMapAsync on an already-pending buffer is a
		// validation error. Return empty to signal "not ready" — callers must
		// handle this (null Image) rather than receiving misleading zeros.
		return Vector<uint8_t>();
	}

	// Reaching here means: either a brand-new entry, or an existing entry
	// whose data was just consumed by Path A (has_data=false, map_complete=true).
	// In the latter case we're about to issue a fresh mapAsync, so reset
	// map_complete first — otherwise the next call's in-flight check would
	// see stale state.
	entry->map_complete = false;
	entry->map_pending = true;
	entry->has_data = false;

	// Copy texture to staging buffer.
	WGPUCommandEncoderDescriptor enc_desc = {};
	WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, &enc_desc);
	for (uint32_t mip_index = 0; mip_index < mips.size(); mip_index++) {
		const ReadbackMip &mip = mips[mip_index];
		WGPUTexelCopyTextureInfo src_info = {};
		src_info.texture = tex->gpu_handle();
		src_info.mipLevel = tex->base_mipmap + mip_index;
		src_info.origin = { 0, 0, tex->view_dimension == WGPUTextureViewDimension_3D ? 0 : tex->base_layer + p_layer };
		WGPUTexelCopyBufferInfo dst_info = {};
		dst_info.buffer = entry->staging;
		dst_info.layout.offset = mip.staging_offset;
		dst_info.layout.bytesPerRow = mip.row_pitch;
		dst_info.layout.rowsPerImage = mip.rows;
		// Compressed mip tails occupy a whole physical block even below 4x4.
		WGPUExtent3D extent = { ((mip.width + block_w - 1) / block_w) * block_w,
			((mip.height + block_h - 1) / block_h) * block_h, mip.depth };
		wgpuCommandEncoderCopyTextureToBuffer(encoder, &src_info, &dst_info, &extent);
	}
	WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(encoder, nullptr);
	wgpuQueueSubmit(queue, 1, &cmd);
	wgpuCommandBufferRelease(cmd);
	wgpuCommandEncoderRelease(encoder);

	WGPUBufferMapCallbackInfo cb = {};
	cb.mode = WGPUCallbackMode_AllowSpontaneous;
	cb.callback = _readback_map_cb;
	cb.userdata1 = entry;
	entry->map_future = wgpuBufferMapAsync(entry->staging, WGPUMapMode_Read, 0, entry->size, cb);

#ifndef __EMSCRIPTEN__
	_wait_for_map(entry->map_future);
	if (entry->has_data) {
		return deliver(entry);
	}
	ERR_FAIL_V_MSG(Vector<uint8_t>(), "WebGPU: texture_get_data: the readback map failed.");
#endif

	// Return empty on first call — signals "not ready" to the caller.
	// Data will be available on the next call after frame_post_draw.
	return Vector<uint8_t>();
}

BitField<RDD::TextureUsageBits> RenderingDeviceDriverWebGPU::texture_get_usages_supported_by_format(DataFormat p_format, bool p_cpu_readable) {
	// If there's no WebGPU equivalent, the format is unsupported.
	if (_data_format_to_wgpu(p_format) == WGPUTextureFormat_Undefined) {
		return 0;
	}

	// A normalized 16-bit integer and a half float have equal byte sizes but
	// different numerical representations. Let callers choose their actual
	// float fallback instead of claiming a raw bit reinterpretation is valid.
	switch (p_format) {
		case DATA_FORMAT_R16_UNORM:
		case DATA_FORMAT_R16_SNORM:
		case DATA_FORMAT_R16G16_UNORM:
		case DATA_FORMAT_R16G16_SNORM:
		case DATA_FORMAT_R16G16B16A16_UNORM:
		case DATA_FORMAT_R16G16B16A16_SNORM:
			return 0;
		default:
			break;
	}

	// These bits apply to every supported format.
	BitField<TextureUsageBits> flags = TEXTURE_USAGE_SAMPLING_BIT | TEXTURE_USAGE_CAN_UPDATE_BIT | TEXTURE_USAGE_CAN_COPY_FROM_BIT | TEXTURE_USAGE_CAN_COPY_TO_BIT;

	// Classify the format into depth/stencil, compressed, or plain color.
	bool is_depth_stencil = false;
	bool is_compressed = false;
	// Which optional compression family the format belongs to (so we can gate on
	// the corresponding adapter feature). Only meaningful when is_compressed.
	bool needs_bc = false;
	bool needs_etc2 = false;
	bool needs_astc = false;

	switch (p_format) {
		// Depth and depth/stencil formats.
		case DATA_FORMAT_D16_UNORM:
		case DATA_FORMAT_X8_D24_UNORM_PACK32:
		case DATA_FORMAT_D32_SFLOAT:
		case DATA_FORMAT_S8_UINT:
		case DATA_FORMAT_D16_UNORM_S8_UINT:
		case DATA_FORMAT_D24_UNORM_S8_UINT:
		case DATA_FORMAT_D32_SFLOAT_S8_UINT:
			is_depth_stencil = true;
			break;

		// BC compressed formats.
		case DATA_FORMAT_BC1_RGB_UNORM_BLOCK:
		case DATA_FORMAT_BC1_RGB_SRGB_BLOCK:
		case DATA_FORMAT_BC1_RGBA_UNORM_BLOCK:
		case DATA_FORMAT_BC1_RGBA_SRGB_BLOCK:
		case DATA_FORMAT_BC2_UNORM_BLOCK:
		case DATA_FORMAT_BC2_SRGB_BLOCK:
		case DATA_FORMAT_BC3_UNORM_BLOCK:
		case DATA_FORMAT_BC3_SRGB_BLOCK:
		case DATA_FORMAT_BC4_UNORM_BLOCK:
		case DATA_FORMAT_BC4_SNORM_BLOCK:
		case DATA_FORMAT_BC5_UNORM_BLOCK:
		case DATA_FORMAT_BC5_SNORM_BLOCK:
		case DATA_FORMAT_BC6H_UFLOAT_BLOCK:
		case DATA_FORMAT_BC6H_SFLOAT_BLOCK:
		case DATA_FORMAT_BC7_UNORM_BLOCK:
		case DATA_FORMAT_BC7_SRGB_BLOCK:
			is_compressed = true;
			needs_bc = true;
			break;
		// ETC2 compressed formats.
		case DATA_FORMAT_ETC2_R8G8B8_UNORM_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8_SRGB_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK:
		case DATA_FORMAT_EAC_R11_UNORM_BLOCK:
		case DATA_FORMAT_EAC_R11_SNORM_BLOCK:
		case DATA_FORMAT_EAC_R11G11_UNORM_BLOCK:
		case DATA_FORMAT_EAC_R11G11_SNORM_BLOCK:
			is_compressed = true;
			needs_etc2 = true;
			break;
		// ASTC compressed formats.
		case DATA_FORMAT_ASTC_4x4_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_4x4_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_5x4_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_5x4_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_5x5_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_5x5_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_6x5_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_6x5_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_6x6_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_6x6_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_8x5_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_8x5_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_8x6_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_8x6_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_8x8_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_8x8_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_10x5_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_10x5_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_10x6_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_10x6_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_10x8_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_10x8_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_10x10_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_10x10_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_12x10_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_12x10_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_12x12_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_12x12_SRGB_BLOCK:
			is_compressed = true;
			needs_astc = true;
			break;

		default:
			break;
	}

	if (is_depth_stencil) {
		flags.set_flag(TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
		// Depth textures can't be updated via CAN_UPDATE (CopyDst is not allowed).
		flags.clear_flag(TEXTURE_USAGE_CAN_UPDATE_BIT);
		return flags;
	}

	if (is_compressed) {
		// Gate on the corresponding optional feature — if the device didn't
		// request it, the WGPU format technically exists in the enum but any
		// attempt to create a texture with it will fail validation. Reporting
		// it as unsupported here lets Godot fall back to CPU decompression.
		if ((needs_bc && !has_texture_compression_bc) ||
				(needs_etc2 && !has_texture_compression_etc2) ||
				(needs_astc && !has_texture_compression_astc)) {
			return 0;
		}
		// Compressed textures: sampling + copy only, no render attachment, no
		// storage. CAN_UPDATE stays set — it maps to WGPUTextureUsage_CopyDst,
		// which is valid for compressed textures (uploaded via queue.writeTexture).
		return flags;
	}

	// Plain color format: render attachment is generally supported.
	flags.set_flag(TEXTURE_USAGE_COLOR_ATTACHMENT_BIT);

	// Storage binding: only formats explicitly listed in the WebGPU spec support it.
	// See https://gpuweb.github.io/gpuweb/#storage-texel-format-capability-matrix
	// Formats not natively supported (R8, RG8, R16, RG16) are included here because
	// Godot's renderer uses them with storage; they are silently upgraded to 32-bit
	// equivalents at WGPUTexture creation time and in WGSL text.
	switch (p_format) {
		case DATA_FORMAT_R8_UNORM:
		case DATA_FORMAT_R8_SNORM:
		case DATA_FORMAT_R8_UINT:
		case DATA_FORMAT_R8_SINT:
		case DATA_FORMAT_R8G8_UNORM:
		case DATA_FORMAT_R8G8_SNORM:
		case DATA_FORMAT_R8G8_UINT:
		case DATA_FORMAT_R8G8_SINT:
		case DATA_FORMAT_R8G8B8A8_UNORM:
		case DATA_FORMAT_R8G8B8A8_SNORM:
		case DATA_FORMAT_R8G8B8A8_UINT:
		case DATA_FORMAT_R8G8B8A8_SINT:
		case DATA_FORMAT_R16_SFLOAT:
		case DATA_FORMAT_R16_UINT:
		case DATA_FORMAT_R16_SINT:
		case DATA_FORMAT_R16_SNORM:
		case DATA_FORMAT_R16_UNORM:
		case DATA_FORMAT_R16G16_SFLOAT:
		case DATA_FORMAT_R16G16_SNORM:
		case DATA_FORMAT_R16G16_UNORM:
		case DATA_FORMAT_R16G16_SINT:
		case DATA_FORMAT_R16G16_UINT:
		case DATA_FORMAT_R16G16B16A16_SFLOAT:
		case DATA_FORMAT_R16G16B16A16_UINT:
		case DATA_FORMAT_R16G16B16A16_SINT:
		case DATA_FORMAT_R32_SFLOAT:
		case DATA_FORMAT_R32_UINT:
		case DATA_FORMAT_R32_SINT:
		case DATA_FORMAT_R32G32_SFLOAT:
		case DATA_FORMAT_R32G32_UINT:
		case DATA_FORMAT_R32G32_SINT:
		case DATA_FORMAT_R32G32B32A32_SFLOAT:
		case DATA_FORMAT_R32G32B32A32_UINT:
		case DATA_FORMAT_R32G32B32A32_SINT:
		case DATA_FORMAT_A2B10G10R10_UNORM_PACK32:
		case DATA_FORMAT_A2B10G10R10_UINT_PACK32:
		case DATA_FORMAT_B10G11R11_UFLOAT_PACK32:
			flags.set_flag(TEXTURE_USAGE_STORAGE_BIT);
			break;
		default:
			break;
	}

	return flags;
}

bool RenderingDeviceDriverWebGPU::texture_can_make_shared_with_format(TextureID p_texture, DataFormat p_format, bool &r_raw_reinterpretation) {
	r_raw_reinterpretation = false;
	// TODO: Check WebGPU view format compatibility rules.
	return true;
}

WGPUTextureUsage RenderingDeviceDriverWebGPU::_texture_usage_to_wgpu(BitField<TextureUsageBits> p_usage) const {
	WGPUTextureUsage flags = 0;
	if (p_usage.has_flag(TEXTURE_USAGE_SAMPLING_BIT)) {
		flags |= WGPUTextureUsage_TextureBinding;
	}
	if (p_usage.has_flag(TEXTURE_USAGE_COLOR_ATTACHMENT_BIT) || p_usage.has_flag(TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
		flags |= WGPUTextureUsage_RenderAttachment;
	}
	if (p_usage.has_flag(TEXTURE_USAGE_STORAGE_BIT) || p_usage.has_flag(TEXTURE_USAGE_STORAGE_ATOMIC_BIT)) {
		flags |= WGPUTextureUsage_StorageBinding;
	}
	if (p_usage.has_flag(TEXTURE_USAGE_CPU_READ_BIT) || p_usage.has_flag(TEXTURE_USAGE_CAN_COPY_FROM_BIT)) {
		flags |= WGPUTextureUsage_CopySrc;
	}
	if (p_usage.has_flag(TEXTURE_USAGE_CAN_UPDATE_BIT) || p_usage.has_flag(TEXTURE_USAGE_CAN_COPY_TO_BIT)) {
		flags |= WGPUTextureUsage_CopyDst;
	}
	return flags;
}

WGPUTextureDimension RenderingDeviceDriverWebGPU::_texture_type_to_dimension(TextureType p_type) const {
	switch (p_type) {
		case TEXTURE_TYPE_1D:
			return WGPUTextureDimension_1D;
		case TEXTURE_TYPE_3D:
			return WGPUTextureDimension_3D;
		default:
			return WGPUTextureDimension_2D;
	}
}

WGPUTextureViewDimension RenderingDeviceDriverWebGPU::_texture_type_to_view_dimension(TextureType p_type) const {
	switch (p_type) {
		case TEXTURE_TYPE_1D:
			return WGPUTextureViewDimension_1D;
		case TEXTURE_TYPE_2D:
			return WGPUTextureViewDimension_2D;
		case TEXTURE_TYPE_3D:
			return WGPUTextureViewDimension_3D;
		case TEXTURE_TYPE_CUBE:
			return WGPUTextureViewDimension_Cube;
		case TEXTURE_TYPE_2D_ARRAY:
			return WGPUTextureViewDimension_2DArray;
		case TEXTURE_TYPE_CUBE_ARRAY:
			return WGPUTextureViewDimension_CubeArray;
		default:
			return WGPUTextureViewDimension_2D;
	}
}

WGPUTextureFormat RenderingDeviceDriverWebGPU::_data_format_to_wgpu(DataFormat p_format) const {
	// O(1) lookup into the static table from pixel_formats_webgpu.h.
	if ((uint32_t)p_format < (uint32_t)DATA_FORMAT_MAX) {
		WGPUTextureFormat fmt = RD_TO_WGPU_FORMAT[(uint32_t)p_format];
		if (fmt != WGPUTextureFormat_Undefined) {
			return fmt;
		}
		// The table maps some formats to Undefined that we can approximate.
		// Fall through to handle these special cases.
	}

	// Fallback approximations for formats not in the base WebGPU spec.
	switch (p_format) {
		// R16/RG16/RGBA16 Unorm/Snorm: not in emdawnwebgpu 4.0.10, use float fallback.
		case DATA_FORMAT_R16_UNORM:
		case DATA_FORMAT_R16_SNORM:
			return WGPUTextureFormat_R16Float;
		case DATA_FORMAT_R16G16_UNORM:
		case DATA_FORMAT_R16G16_SNORM:
			return WGPUTextureFormat_RG16Float;
		case DATA_FORMAT_R16G16B16A16_UNORM:
		case DATA_FORMAT_R16G16B16A16_SNORM:
			return WGPUTextureFormat_RGBA16Float;
		// No depth16+stencil8 in WebGPU; use depth24plus-stencil8 as nearest approximation.
		case DATA_FORMAT_D16_UNORM_S8_UINT:
			return WGPUTextureFormat_Depth24PlusStencil8;
		// 3-component (RGB) formats don't exist as WebGPU *texture* formats, only as
		// vertex attribute formats (handled by _data_format_to_wgpu_vertex). Return
		// Undefined silently here — texture_get_usages_supported_by_format probes every
		// DataFormat for texture-usage compat, and we don't want to spam warnings for
		// legitimate vertex-only formats.
		case DATA_FORMAT_R32G32B32_UINT:
		case DATA_FORMAT_R32G32B32_SINT:
		case DATA_FORMAT_R32G32B32_SFLOAT:
		case DATA_FORMAT_R16G16B16_UNORM:
		case DATA_FORMAT_R16G16B16_SNORM:
		case DATA_FORMAT_R16G16B16_UINT:
		case DATA_FORMAT_R16G16B16_SINT:
		case DATA_FORMAT_R16G16B16_SFLOAT:
		case DATA_FORMAT_R8G8B8_UNORM:
		case DATA_FORMAT_R8G8B8_SNORM:
		case DATA_FORMAT_R8G8B8_UINT:
		case DATA_FORMAT_R8G8B8_SINT:
			return WGPUTextureFormat_Undefined;
		default: {
			static thread_local LocalVector<int> warned_formats;
			int ifmt = (int)p_format;
			bool already_warned = false;
			for (uint32_t i = 0; i < warned_formats.size(); i++) {
				if (warned_formats[i] == ifmt) {
					already_warned = true;
					break;
				}
			}
			if (!already_warned) {
				warned_formats.push_back(ifmt);
				WARN_PRINT(vformat("WebGPU: Unsupported DataFormat %d (further occurrences suppressed)", ifmt));
			}
			return WGPUTextureFormat_Undefined;
		}
	}
}

// WebGPU does not support R8/RG8/R16/RG16 as storage texel formats. Any texture or
// render target that must carry STORAGE usage has to be created as a 32-bit variant
// instead. This helper centralizes that promotion so texture_create() and
// render_pipeline_create() stay in sync — otherwise a texture upgraded to R32Float
// gets bound to a pipeline that was built for R8Unorm and every submit fails with a
// GPUValidationError. Canvas SDF (R8_UNORM + STORAGE_BIT + COLOR_ATTACHMENT_BIT) is
// the motivating case.
WGPUTextureFormat RenderingDeviceDriverWebGPU::_promote_storage_format(WGPUTextureFormat p_format) const {
	switch (p_format) {
		// 8-bit formats: with texture-formats-tier1, these are valid storage texel
		// formats natively. Keeping the original format preserves blendable/filterable
		// properties (R32Float is not blendable on Adreno without float32-blendable).
		// The WGSL r8/rg8 replacement is also tier1-conditional, so shader and texture
		// formats stay in sync.
		case WGPUTextureFormat_R8Unorm:
		case WGPUTextureFormat_R8Snorm:
			if (has_texture_formats_tier1) {
				return p_format;
			}
			return WGPUTextureFormat_R32Float;
		case WGPUTextureFormat_R8Uint:
			if (has_texture_formats_tier1) {
				return p_format;
			}
			return WGPUTextureFormat_R32Uint;
		case WGPUTextureFormat_R8Sint:
			if (has_texture_formats_tier1) {
				return p_format;
			}
			return WGPUTextureFormat_R32Sint;
		case WGPUTextureFormat_RG8Unorm:
		case WGPUTextureFormat_RG8Snorm:
			if (has_texture_formats_tier1) {
				return p_format;
			}
			return WGPUTextureFormat_RG32Float;
		case WGPUTextureFormat_RG8Uint:
			if (has_texture_formats_tier1) {
				return p_format;
			}
			return WGPUTextureFormat_RG32Uint;
		case WGPUTextureFormat_RG8Sint:
			if (has_texture_formats_tier1) {
				return p_format;
			}
			return WGPUTextureFormat_RG32Sint;
		// The device may lack packed storage formats even when they are valid
		// sampled textures. Match the WGSL declaration and all shared views.
		case WGPUTextureFormat_RGB10A2Unorm:
		case WGPUTextureFormat_RG11B10Ufloat:
			return has_texture_formats_tier2 ? p_format : WGPUTextureFormat_RGBA16Float;
		case WGPUTextureFormat_RGB10A2Uint:
			return has_texture_formats_tier2 ? p_format : WGPUTextureFormat_RGBA16Uint;
		// 16-bit formats: always promote. Shaders reference the 32-bit version
		// and there is no matching WGSL replacement for these.
		case WGPUTextureFormat_R16Float:
			// R16Snorm/R16Unorm not in base emdawnwebgpu 4.0.10 headers
			return WGPUTextureFormat_R32Float;
		case WGPUTextureFormat_R16Uint:
			return WGPUTextureFormat_R32Uint;
		case WGPUTextureFormat_R16Sint:
			return WGPUTextureFormat_R32Sint;
		case WGPUTextureFormat_RG16Float:
			// RG16Snorm/RG16Unorm not in base emdawnwebgpu 4.0.10 headers
			return WGPUTextureFormat_RG32Float;
		case WGPUTextureFormat_RG16Uint:
			return WGPUTextureFormat_RG32Uint;
		case WGPUTextureFormat_RG16Sint:
			return WGPUTextureFormat_RG32Sint;
		// RGBA16Snorm/RGBA16Unorm not in base emdawnwebgpu 4.0.10 headers
		default:
			return p_format;
	}
}

RDD::DataFormat RenderingDeviceDriverWebGPU::_wgpu_to_data_format(WGPUTextureFormat p_format) const {
	// TODO: Full reverse mapping. For now, handle common cases.
	switch (p_format) {
		case WGPUTextureFormat_BGRA8Unorm:
			return DATA_FORMAT_B8G8R8A8_UNORM;
		case WGPUTextureFormat_RGBA8Unorm:
			return DATA_FORMAT_R8G8B8A8_UNORM;
		default:
			return DATA_FORMAT_MAX;
	}
}

WGPUVertexFormat RenderingDeviceDriverWebGPU::_data_format_to_wgpu_vertex(DataFormat p_format) {
	switch (p_format) {
		case DATA_FORMAT_R32_SFLOAT:
			return WGPUVertexFormat_Float32;
		case DATA_FORMAT_R32G32_SFLOAT:
			return WGPUVertexFormat_Float32x2;
		case DATA_FORMAT_R32G32B32_SFLOAT:
			return WGPUVertexFormat_Float32x3;
		case DATA_FORMAT_R32G32B32A32_SFLOAT:
			return WGPUVertexFormat_Float32x4;
		case DATA_FORMAT_R32_UINT:
			return WGPUVertexFormat_Uint32;
		case DATA_FORMAT_R32G32_UINT:
			return WGPUVertexFormat_Uint32x2;
		case DATA_FORMAT_R32G32B32_UINT:
			return WGPUVertexFormat_Uint32x3;
		case DATA_FORMAT_R32G32B32A32_UINT:
			return WGPUVertexFormat_Uint32x4;
		case DATA_FORMAT_R32_SINT:
			return WGPUVertexFormat_Sint32;
		case DATA_FORMAT_R32G32_SINT:
			return WGPUVertexFormat_Sint32x2;
		case DATA_FORMAT_R32G32B32_SINT:
			return WGPUVertexFormat_Sint32x3;
		case DATA_FORMAT_R32G32B32A32_SINT:
			return WGPUVertexFormat_Sint32x4;
		case DATA_FORMAT_R16G16_SFLOAT:
			return WGPUVertexFormat_Float16x2;
		case DATA_FORMAT_R16G16B16A16_SFLOAT:
			return WGPUVertexFormat_Float16x4;
		case DATA_FORMAT_R16G16_UINT:
			return WGPUVertexFormat_Uint16x2;
		case DATA_FORMAT_R16G16B16A16_UINT:
			return WGPUVertexFormat_Uint16x4;
		case DATA_FORMAT_R16G16_SINT:
			return WGPUVertexFormat_Sint16x2;
		case DATA_FORMAT_R16G16B16A16_SINT:
			return WGPUVertexFormat_Sint16x4;
		case DATA_FORMAT_R16G16_UNORM:
			return WGPUVertexFormat_Unorm16x2;
		case DATA_FORMAT_R16G16B16A16_UNORM:
			return WGPUVertexFormat_Unorm16x4;
		case DATA_FORMAT_R16G16_SNORM:
			return WGPUVertexFormat_Snorm16x2;
		case DATA_FORMAT_R16G16B16A16_SNORM:
			return WGPUVertexFormat_Snorm16x4;
		case DATA_FORMAT_R8G8_UNORM:
			return WGPUVertexFormat_Unorm8x2;
		case DATA_FORMAT_R8G8B8A8_UNORM:
			return WGPUVertexFormat_Unorm8x4;
		case DATA_FORMAT_R8G8_SNORM:
			return WGPUVertexFormat_Snorm8x2;
		case DATA_FORMAT_R8G8B8A8_SNORM:
			return WGPUVertexFormat_Snorm8x4;
		case DATA_FORMAT_R8G8_UINT:
			return WGPUVertexFormat_Uint8x2;
		case DATA_FORMAT_R8G8B8A8_UINT:
			return WGPUVertexFormat_Uint8x4;
		case DATA_FORMAT_R8G8_SINT:
			return WGPUVertexFormat_Sint8x2;
		case DATA_FORMAT_R8G8B8A8_SINT:
			return WGPUVertexFormat_Sint8x4;
		case DATA_FORMAT_A2B10G10R10_UNORM_PACK32:
			return WGPUVertexFormat_Unorm10_10_10_2;
		default:
			WARN_PRINT(vformat("WebGPU: Unsupported vertex DataFormat %d", (int)p_format));
			return (WGPUVertexFormat)0;
	}
}

// =============================================================================
// SAMPLERS
// =============================================================================

void RenderingDeviceDriverWebGPU::pipeline_set_async_creation(bool p_enabled) {
	pipeline_create_async = p_enabled;
}

bool RenderingDeviceDriverWebGPU::pipeline_is_ready(PipelineID p_pipeline) {
	WGPipelineWrapper *pw = (WGPipelineWrapper *)(p_pipeline.id);
	if (pw == nullptr) {
		return true;
	}
	MutexLock lock(pw->mutex);
	return pw->ready;
}

bool RenderingDeviceDriverWebGPU::pipeline_has_failed(PipelineID p_pipeline) {
	WGPipelineWrapper *pw = (WGPipelineWrapper *)(p_pipeline.id);
	if (pw == nullptr) {
		return true;
	}
	MutexLock lock(pw->mutex);
	return pw->failed;
}

uint32_t RenderingDeviceDriverWebGPU::pipeline_get_pending_async_creation_count() const {
	return _pending_async_pipeline_creations.get();
}

RDD::SamplerID RenderingDeviceDriverWebGPU::sampler_create(const SamplerState &p_state) {
	WGPUSamplerDescriptor desc = {};

	auto map_filter = [](SamplerFilter f) -> WGPUFilterMode {
		return (f == SAMPLER_FILTER_LINEAR) ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest;
	};
	auto map_address = [](SamplerRepeatMode m) -> WGPUAddressMode {
		switch (m) {
			case SAMPLER_REPEAT_MODE_REPEAT:
				return WGPUAddressMode_Repeat;
			case SAMPLER_REPEAT_MODE_MIRRORED_REPEAT:
				return WGPUAddressMode_MirrorRepeat;
			default:
				return WGPUAddressMode_ClampToEdge;
		}
	};
	auto map_compare = [](CompareOperator op) -> WGPUCompareFunction {
		switch (op) {
			case COMPARE_OP_NEVER:
				return WGPUCompareFunction_Never;
			case COMPARE_OP_LESS:
				return WGPUCompareFunction_Less;
			case COMPARE_OP_EQUAL:
				return WGPUCompareFunction_Equal;
			case COMPARE_OP_LESS_OR_EQUAL:
				return WGPUCompareFunction_LessEqual;
			case COMPARE_OP_GREATER:
				return WGPUCompareFunction_Greater;
			case COMPARE_OP_NOT_EQUAL:
				return WGPUCompareFunction_NotEqual;
			case COMPARE_OP_GREATER_OR_EQUAL:
				return WGPUCompareFunction_GreaterEqual;
			case COMPARE_OP_ALWAYS:
				return WGPUCompareFunction_Always;
			default:
				return WGPUCompareFunction_Undefined;
		}
	};

	desc.magFilter = map_filter(p_state.mag_filter);
	desc.minFilter = map_filter(p_state.min_filter);
	desc.mipmapFilter = (p_state.mip_filter == SAMPLER_FILTER_LINEAR) ? WGPUMipmapFilterMode_Linear : WGPUMipmapFilterMode_Nearest;
	desc.addressModeU = map_address(p_state.repeat_u);
	desc.addressModeV = map_address(p_state.repeat_v);
	desc.addressModeW = map_address(p_state.repeat_w);
	// WebGPU requires 0 <= lodMinClamp <= lodMaxClamp. Godot carries Vulkan's
	// "unbounded" idiom of -1000..1000, which WebGPU rejects outright:
	// "LOD clamp bounds contain a negative number". Clamping to 0 is equivalent -
	// there is no such thing as a negative mip level.
	desc.lodMinClamp = MAX(0.0f, p_state.min_lod);
	desc.lodMaxClamp = MAX(desc.lodMinClamp, p_state.max_lod);

	if (p_state.enable_compare) {
		desc.compare = map_compare(p_state.compare_op);
	}

	if (p_state.use_anisotropy) {
		desc.maxAnisotropy = (uint16_t)p_state.anisotropy_max;
		// WebGPU requires minFilter, magFilter, and mipmapFilter to all be
		// Linear when maxAnisotropy > 1.
		if (desc.maxAnisotropy > 1) {
			desc.minFilter = WGPUFilterMode_Linear;
			desc.magFilter = WGPUFilterMode_Linear;
			desc.mipmapFilter = WGPUMipmapFilterMode_Linear;
		}
	} else {
		desc.maxAnisotropy = 1;
	}

	WGPUSampler sampler = wgpuDeviceCreateSampler(device, &desc);
	ERR_FAIL_COND_V(sampler == nullptr, SamplerID());

	// Keep the descriptor: WebGPU forbids filtering samplers on depth textures, so
	// a shader that reads a depth texture without comparison needs a non-filtering
	// twin of whatever sampler Godot bound (see _nonfiltering_twin).
	desc.label = {};
	sampler_descriptors.insert(sampler, desc);

	// Store the WGPUSampler handle directly as the ID (no wrapper struct needed).
	return SamplerID((uint64_t)sampler);
}

void RenderingDeviceDriverWebGPU::sampler_free(SamplerID p_sampler) {
	WGPUSampler sampler = (WGPUSampler)(p_sampler.id);
	if (sampler) {
		if (WGPUSampler *twin = nonfiltering_twins.getptr(sampler)) {
			sampler_descriptors.erase(*twin);
			wgpuSamplerRelease(*twin);
			nonfiltering_twins.erase(sampler);
		}
		sampler_descriptors.erase(sampler);
		wgpuSamplerRelease(sampler);
	}
}

// Return a sampler compatible with the binding type declared by the translated
// WGSL. Besides comparison/plain mismatches on dead bindings, depth textures read
// without comparison force a NonFiltering layout even when Godot supplied a
// linear sampler. Combined sampler+texture uniforms are covered by
// _layout_sampler_type too.
WGPUSampler RenderingDeviceDriverWebGPU::_compatible_sampler(WGPUSampler p_sampler, const WGShader *p_shader, uint32_t p_set_index, uint32_t p_binding) {
	if (p_sampler == nullptr) {
		return p_sampler;
	}

	WGPUSamplerBindingType target_type = _layout_sampler_type(p_shader, p_set_index, p_binding);
	if (target_type == WGPUSamplerBindingType_BindingNotUsed || target_type == WGPUSamplerBindingType_Undefined) {
		return p_sampler;
	}

	const WGPUSamplerDescriptor *desc = sampler_descriptors.getptr(p_sampler);
	if (desc == nullptr) {
		if (target_type == WGPUSamplerBindingType_Comparison && dummy_comparison_sampler) {
			return dummy_comparison_sampler;
		}
		if (target_type == WGPUSamplerBindingType_NonFiltering && dummy_nonfiltering_sampler) {
			return dummy_nonfiltering_sampler;
		}
		return p_sampler;
	}

	const bool is_comparison = desc->compare != WGPUCompareFunction_Undefined;
	const bool is_filtering = !is_comparison &&
			(desc->magFilter == WGPUFilterMode_Linear ||
					desc->minFilter == WGPUFilterMode_Linear ||
					desc->mipmapFilter == WGPUMipmapFilterMode_Linear ||
					desc->maxAnisotropy > 1);

	if (target_type == WGPUSamplerBindingType_Comparison) {
		return is_comparison ? p_sampler : dummy_comparison_sampler;
	}
	if (target_type == WGPUSamplerBindingType_NonFiltering) {
		if (is_comparison) {
			return dummy_nonfiltering_sampler;
		}
		return is_filtering ? _nonfiltering_twin(p_sampler) : p_sampler;
	}
	if (target_type == WGPUSamplerBindingType_Filtering && is_comparison) {
		return dummy_filtering_sampler;
	}
	return p_sampler;
}

// A copy of p_sampler with filtering turned off, for binding into a slot the
// layout declares non-filtering. Address modes and LOD clamps are preserved, so
// only the interpolation changes - which is the most WebGPU permits when reading
// a depth texture without a comparison sampler.
WGPUSampler RenderingDeviceDriverWebGPU::_nonfiltering_twin(WGPUSampler p_sampler) {
	if (p_sampler == nullptr) {
		return nullptr;
	}
	if (WGPUSampler *existing = nonfiltering_twins.getptr(p_sampler)) {
		return *existing;
	}
	const WGPUSamplerDescriptor *desc = sampler_descriptors.getptr(p_sampler);
	if (desc == nullptr) {
		return p_sampler;
	}
	WGPUSamplerDescriptor twin_desc = *desc;
	twin_desc.magFilter = WGPUFilterMode_Nearest;
	twin_desc.minFilter = WGPUFilterMode_Nearest;
	twin_desc.mipmapFilter = WGPUMipmapFilterMode_Nearest;
	twin_desc.maxAnisotropy = 1;
	WGPUSampler twin = wgpuDeviceCreateSampler(device, &twin_desc);
	if (twin == nullptr) {
		return p_sampler;
	}
	twin_desc.label = {};
	sampler_descriptors.insert(twin, twin_desc);
	nonfiltering_twins.insert(p_sampler, twin);
	return twin;
}

bool RenderingDeviceDriverWebGPU::sampler_is_format_supported_for_filter(DataFormat p_format, SamplerFilter p_filter) {
	if (p_filter == SAMPLER_FILTER_NEAREST) {
		return true; // All formats support nearest filtering.
	}
	// Linear filtering rules on WebGPU:
	//   - 32-bit float formats (R32F / RG32F / RGBA32F) require the "float32-filterable"
	//     optional feature. Without it the sampler must use NEAREST.
	//   - Integer formats (UINT / SINT) are never filterable in any API.
	//   - All other formats (8/16-bit normalized, 16F, SRGB, BCn/ETC2/ASTC, depth) are
	//     filterable on any spec-compliant WebGPU implementation.
	switch (p_format) {
		// 32-bit float formats — gated on the float32-filterable optional feature.
		case DATA_FORMAT_R32_SFLOAT:
		case DATA_FORMAT_R32G32_SFLOAT:
		case DATA_FORMAT_R32G32B32_SFLOAT:
		case DATA_FORMAT_R32G32B32A32_SFLOAT:
			return float32_filterable_supported;

		// Integer formats — never filterable.
		case DATA_FORMAT_R8_UINT:
		case DATA_FORMAT_R8_SINT:
		case DATA_FORMAT_R8G8_UINT:
		case DATA_FORMAT_R8G8_SINT:
		case DATA_FORMAT_R8G8B8A8_UINT:
		case DATA_FORMAT_R8G8B8A8_SINT:
		case DATA_FORMAT_R16_UINT:
		case DATA_FORMAT_R16_SINT:
		case DATA_FORMAT_R16G16_UINT:
		case DATA_FORMAT_R16G16_SINT:
		case DATA_FORMAT_R16G16B16A16_UINT:
		case DATA_FORMAT_R16G16B16A16_SINT:
		case DATA_FORMAT_R32_UINT:
		case DATA_FORMAT_R32_SINT:
		case DATA_FORMAT_R32G32_UINT:
		case DATA_FORMAT_R32G32_SINT:
		case DATA_FORMAT_R32G32B32A32_UINT:
		case DATA_FORMAT_R32G32B32A32_SINT:
			return false;

		default:
			return true;
	}
}

// =============================================================================
// VERTEX FORMAT
// =============================================================================

RDD::VertexFormatID RenderingDeviceDriverWebGPU::vertex_format_create(Span<VertexAttribute> p_vertex_attribs, const VertexAttributeBindingsMap &p_vertex_bindings) {
	WGVertexFormat *vf = new WGVertexFormat();

	// Build attribute list.
	for (uint32_t i = 0; i < p_vertex_attribs.size(); i++) {
		const VertexAttribute &va = p_vertex_attribs[i];
		WGVertexFormat::Attribute attr;
		attr.location = va.location;
		attr.format = _data_format_to_wgpu_vertex(va.format);
		attr.offset = va.offset;
		attr.binding = (va.binding == UINT32_MAX) ? i : va.binding;
		vf->attributes.push_back(attr);
	}

	// Build binding list from p_vertex_bindings map.
	if (!p_vertex_bindings.is_empty()) {
		uint32_t max_binding = 0;
		for (const KeyValue<uint32_t, VertexAttributeBinding> &kv : p_vertex_bindings) {
			max_binding = MAX(max_binding, kv.key);
		}
		vf->bindings.resize(max_binding + 1);
		for (const KeyValue<uint32_t, VertexAttributeBinding> &kv : p_vertex_bindings) {
			vf->bindings[kv.key].stride = kv.value.stride;
			vf->bindings[kv.key].step_mode = (kv.value.frequency == VERTEX_FREQUENCY_INSTANCE)
					? WGPUVertexStepMode_Instance
					: WGPUVertexStepMode_Vertex;
		}
	} else {
		// Build bindings from vertex attribute data (stride/frequency stored per-attribute in older API).
		HashMap<uint32_t, bool> seen;
		for (uint32_t i = 0; i < p_vertex_attribs.size(); i++) {
			const VertexAttribute &va = p_vertex_attribs[i];
			uint32_t binding = (va.binding == UINT32_MAX) ? i : va.binding;
			if (!seen.has(binding)) {
				if (vf->bindings.size() <= binding) {
					vf->bindings.resize(binding + 1);
				}
				vf->bindings[binding].stride = va.stride;
				vf->bindings[binding].step_mode = (va.frequency == VERTEX_FREQUENCY_INSTANCE)
						? WGPUVertexStepMode_Instance
						: WGPUVertexStepMode_Vertex;
				seen[binding] = true;
			}
		}
	}

	return VertexFormatID(vf);
}

void RenderingDeviceDriverWebGPU::vertex_format_free(VertexFormatID p_vertex_format) {
	WGVertexFormat *vf = (WGVertexFormat *)(p_vertex_format.id);
	delete vf;
}

// =============================================================================
// BARRIERS (ALL NO-OPS)
// =============================================================================

void RenderingDeviceDriverWebGPU::command_pipeline_barrier(
		CommandBufferID p_cmd_buffer,
		BitField<PipelineStageBits> p_src_stages,
		BitField<PipelineStageBits> p_dst_stages,
		VectorView<MemoryAccessBarrier> p_memory_barriers,
		VectorView<BufferBarrier> p_buffer_barriers,
		VectorView<TextureBarrier> p_texture_barriers,
		VectorView<AccelerationStructureBarrier> p_acceleration_structure_barriers) {
	// No-op: WebGPU handles synchronization automatically.
}

// =============================================================================
// FENCES
// =============================================================================

RDD::FenceID RenderingDeviceDriverWebGPU::fence_create() {
	WGFence *fence = new WGFence();
	return FenceID(fence);
}

Error RenderingDeviceDriverWebGPU::fence_wait(FenceID p_fence) {
	WGFence *fence = (WGFence *)(p_fence.id);
	ERR_FAIL_NULL_V(fence, ERR_INVALID_PARAMETER);

#ifndef __EMSCRIPTEN__
	// Native Dawn provides an actual waitable future. Waiting here is required:
	// force-signaling (the browser fallback below) can let Godot recycle GPU
	// resources before Metal has completed the preceding frame.
	if (fence->pending_work_done_callbacks > 0) {
		WGPUInstance inst = context_driver ? context_driver->get_instance() : nullptr;
		ERR_FAIL_NULL_V(inst, ERR_CANT_ACQUIRE_RESOURCE);
		WGPUFutureWaitInfo wait_info = WGPU_FUTURE_WAIT_INFO_INIT;
		wait_info.future = fence->completion_future;
		WGPUWaitStatus status = wgpuInstanceWaitAny(inst, 1, &wait_info, UINT64_MAX);
		ERR_FAIL_COND_V_MSG(status != WGPUWaitStatus_Success || !wait_info.completed,
				ERR_CANT_ACQUIRE_RESOURCE, "WebGPU: Failed waiting for Dawn queue completion.");
	}
	return fence->signaled ? OK : ERR_CANT_ACQUIRE_RESOURCE;
#else
	// In the browser's single-threaded model, GPU work submitted via
	// wgpuQueueSubmit completes asynchronously.  The emdawnwebgpu
	// implementation resolves AllowSpontaneous callbacks during
	// wgpuInstanceProcessEvents.  Poll the instance to allow the
	// work-done callback (registered in command_queue_execute_and_present)
	// to fire and set fence->signaled = true.
	WGPUInstance inst = context_driver ? context_driver->get_instance() : nullptr;
	if (inst) {
		wgpuInstanceProcessEvents(inst);
	}

	// On single-threaded WASM, the callback may not fire until the next
	// browser event loop tick. Between frames the GPU typically completes
	// the previous frame's work, so the callback fires during processEvents
	// above. If it hasn't fired yet, we force-signal to avoid deadlock —
	// the engine calls fence_wait at frame start for the *previous* frame's
	// fence, so the GPU has had a full frame duration to finish.
	if (!fence->signaled) {
		fence->signaled = true;
	}
	return OK;
#endif
}

void RenderingDeviceDriverWebGPU::fence_free(FenceID p_fence) {
	WGFence *fence = (WGFence *)(p_fence.id);
	if (!fence) {
		return;
	}

#ifndef __EMSCRIPTEN__
	// WaitAnyOnly callbacks are delivered by fence_wait, so drain an outstanding
	// future before releasing its userdata.
	if (fence->pending_work_done_callbacks > 0 && fence_wait(p_fence) != OK) {
		ERR_PRINT("WebGPU: Could not drain Dawn queue completion before freeing a fence.");
		return;
	}
	delete fence;
#else
	// The nonblocking browser wait permits reuse with several callbacks in
	// flight. Keep their shared userdata until the last completion drains.
	if (fence->pending_work_done_callbacks > 0) {
		fence->freed = true;
		return;
	}

	delete fence;
#endif
}

// =============================================================================
// SEMAPHORES (NO-OPS - single queue)
// =============================================================================

RDD::SemaphoreID RenderingDeviceDriverWebGPU::semaphore_create() {
	WGSemaphore *sem = new WGSemaphore();
	return SemaphoreID(sem);
}

void RenderingDeviceDriverWebGPU::semaphore_free(SemaphoreID p_semaphore) {
	WGSemaphore *sem = (WGSemaphore *)(p_semaphore.id);
	delete sem;
}

// =============================================================================
// COMMAND BUFFERS
// =============================================================================

RDD::CommandQueueFamilyID RenderingDeviceDriverWebGPU::command_queue_family_get(BitField<CommandQueueFamilyBits> p_cmd_queue_family_bits, RenderingContextDriver::SurfaceID p_surface) {
	return CommandQueueFamilyID(1); // Single family that supports everything.
}

RDD::CommandQueueID RenderingDeviceDriverWebGPU::command_queue_create(CommandQueueFamilyID p_cmd_queue_family, bool p_identify_as_main_queue) {
	WGCommandQueue *cq = new WGCommandQueue();
	cq->queue = queue; // Share the single device queue.
	return CommandQueueID(cq);
}

Error RenderingDeviceDriverWebGPU::command_queue_execute_and_present(CommandQueueID p_cmd_queue, VectorView<SemaphoreID> p_wait_semaphores, VectorView<CommandBufferID> p_cmd_buffers, VectorView<SemaphoreID> p_cmd_semaphores, FenceID p_cmd_fence, VectorView<SwapChainID> p_swap_chains) {
	// Submit all command buffers.
	LocalVector<WGPUCommandBuffer> wgpu_cmd_buffers;
	for (uint32_t i = 0; i < p_cmd_buffers.size(); i++) {
		WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffers[i].id);
		if (cmd && cmd->finished_buffer) {
			wgpu_cmd_buffers.push_back(cmd->finished_buffer);
		}
	}

	if (wgpu_cmd_buffers.size() > 0) {
		// Flush coalesced staging spans before submit — the command buffers
		// carry encoder copies that read them (see command_copy_buffer).
		_flush_pending_staging_uploads();

		// Flush batched push constant data to GPU before submitting command buffers.
		if (push_constant_shadow_dirty_start < push_constant_shadow_dirty_end) {
			wgpuQueueWriteBuffer(queue, push_constant_ring_buffer, push_constant_shadow_dirty_start,
					push_constant_shadow + push_constant_shadow_dirty_start,
					push_constant_shadow_dirty_end - push_constant_shadow_dirty_start);
			push_constant_shadow_dirty_start = UINT32_MAX;
			push_constant_shadow_dirty_end = 0;
		}

		uint64_t _submit_t0 = OS::get_singleton()->get_ticks_usec();
		wgpuQueueSubmit(queue, wgpu_cmd_buffers.size(), wgpu_cmd_buffers.ptr());
		// The frame's copies are now queued behind this submit; anything the
		// next frame writes into the ring lands after them in queue order,
		// so the cursor can wrap to zero without fencing.
		upload_ring_used = 0;
		upload_ring_flushed = 0;
		uint64_t _submit_dt = OS::get_singleton()->get_ticks_usec() - _submit_t0;
		if (_submit_dt > 20000) {
			print_line(vformat("[SUBMITTIME] %.1fms cmds=%d", _submit_dt / 1000.0, (int)wgpu_cmd_buffers.size()));
		}
		// Diagnostic: log submit count for the first few frames.
#if defined(WEBGPU_VERBOSE) && defined(__EMSCRIPTEN__)
		static int _submit_log = 0;
		if (_submit_log < 10) {
			EM_ASM({ console.log('[DIAG-SUBMIT] frame=' + $0 + ' cmds=' + $1); }, _submit_log, (int)wgpu_cmd_buffers.size());
			_submit_log++;
		}
#endif // WEBGPU_VERBOSE
	}

	// Signal fence when GPU work completes via async callback.
	if (p_cmd_fence) {
		WGFence *fence = (WGFence *)(p_cmd_fence.id);
		if (fence) {
			fence->signaled = false;
			fence->pending_work_done_callbacks++;
			WGPUQueueWorkDoneCallbackInfo cb = {};
#ifdef __EMSCRIPTEN__
			cb.mode = WGPUCallbackMode_AllowSpontaneous;
#else
			cb.mode = WGPUCallbackMode_WaitAnyOnly;
#endif
			cb.callback = _fence_work_done_callback;
			cb.userdata1 = fence;
			cb.userdata2 = nullptr;
			fence->completion_future = wgpuQueueOnSubmittedWorkDone(queue, cb);
		}
	}

	// Present swap chains.
	for (uint32_t i = 0; i < p_swap_chains.size(); i++) {
		WGSwapChain *sc = (WGSwapChain *)(p_swap_chains[i].id);
		if (sc && sc->surface) {
#ifndef __EMSCRIPTEN__
			wgpuSurfacePresent(sc->surface);
#endif
			// Post-submit diagnostic clear DISABLED — only pre-submit CYAN is active.
			// This lets us see if Godot's submit overwrites the cyan.

			// Release the surface texture and view so the browser can composite the
			// frame within this requestAnimationFrame callback. If we hold onto the
			// texture reference until next frame's acquire, the browser won't present
			// the rendered content.
			if (sc->current_view) {
				wgpuTextureViewRelease(sc->current_view);
				sc->current_view = nullptr;
			}
			if (sc->current_texture) {
				wgpuTextureRelease(sc->current_texture);
				sc->current_texture = nullptr;
			}
		}
	}

	// Flush any WGSL cache entries that did not reach a full batch (the tail of
	// boot compilation); rate-limited to one file write per 2 s.
	_wgsl_disk_cache_flush(false);

	// Clear finished command buffers (they are consumed by submit).
	for (uint32_t i = 0; i < p_cmd_buffers.size(); i++) {
		WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffers[i].id);
		if (cmd) {
			// Trigger async readback for any query pools that had timestamps resolved.
			for (uint32_t j = 0; j < cmd->written_query_pools.size(); j++) {
				WGQueryPool *pool = cmd->written_query_pools[j];
				if (pool->readback_pending && pool->readback_buffer) {
					// Only issue mapAsync if the buffer is actually in Unmapped state.
					// If a previous map is still pending (GPU hasn't completed), skip.
					WGPUBufferMapState state = wgpuBufferGetMapState(pool->readback_buffer);
					if (state != WGPUBufferMapState_Unmapped) {
						continue;
					}
					pool->map_generation++;
					WGPUBufferMapCallbackInfo cb_info = {};
#ifdef __EMSCRIPTEN__
					cb_info.mode = WGPUCallbackMode_AllowSpontaneous;
#else
					cb_info.mode = WGPUCallbackMode_WaitAnyOnly;
#endif
					cb_info.callback = _timestamp_readback_callback;
					cb_info.userdata1 = pool;
					cb_info.userdata2 = (void *)(uintptr_t)pool->map_generation;
					pool->map_future = wgpuBufferMapAsync(pool->readback_buffer, WGPUMapMode_Read, 0, sizeof(uint64_t) * pool->count, cb_info);
				}
			}
			cmd->written_query_pools.clear();
			// Submission does not consume the reference: without an explicit release
			// every frame leaks its command buffers (JS-table entry plus Dawn's
			// encoded commands), ~2 per frame, which slowly grows the tab without
			// bound. Measured at +21.5k live GPUCommandBuffer objects per 3 min.
			if (cmd->finished_buffer) {
				wgpuCommandBufferRelease(cmd->finished_buffer);
			}
			cmd->finished_buffer = nullptr;
		}
	}

	return OK;
}

void RenderingDeviceDriverWebGPU::command_queue_free(CommandQueueID p_cmd_queue) {
	WGCommandQueue *cq = (WGCommandQueue *)(p_cmd_queue.id);
	delete cq;
}

RDD::CommandPoolID RenderingDeviceDriverWebGPU::command_pool_create(CommandQueueFamilyID p_cmd_queue_family, CommandBufferType p_cmd_buffer_type) {
	WGCommandPool *pool = new WGCommandPool();
	pool->buffer_type = p_cmd_buffer_type;
	return CommandPoolID(pool);
}

bool RenderingDeviceDriverWebGPU::command_pool_reset(CommandPoolID p_cmd_pool) {
	// Nothing to reset — each command buffer creates its own encoder.
	return true;
}

void RenderingDeviceDriverWebGPU::command_pool_free(CommandPoolID p_cmd_pool) {
	WGCommandPool *pool = (WGCommandPool *)(p_cmd_pool.id);
	delete pool;
}

RDD::CommandBufferID RenderingDeviceDriverWebGPU::command_buffer_create(CommandPoolID p_cmd_pool) {
	WGCommandBuffer *cmd = new WGCommandBuffer();
	return CommandBufferID(cmd);
}

bool RenderingDeviceDriverWebGPU::command_buffer_begin(CommandBufferID p_cmd_buffer) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL_V(cmd, false);

	// A finished buffer that never reached submit (reset without execute) must
	// still be released, or re-recording leaks the previous recording.
	if (cmd->finished_buffer) {
		wgpuCommandBufferRelease(cmd->finished_buffer);
		cmd->finished_buffer = nullptr;
	}

	WGPUCommandEncoderDescriptor desc = {};
	cmd->encoder = wgpuDeviceCreateCommandEncoder(device, &desc);
	ERR_FAIL_COND_V(cmd->encoder == nullptr, false);

	cmd->active_encoder = WGCommandBuffer::NONE;
	cmd->push_constants_dirty = false;
	cmd->push_constant_data_len = 0;

	return true;
}

bool RenderingDeviceDriverWebGPU::command_buffer_begin_secondary(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, uint32_t p_subpass, FramebufferID p_framebuffer) {
	// WebGPU has no secondary command buffers. Treat as primary.
	return command_buffer_begin(p_cmd_buffer);
}

void RenderingDeviceDriverWebGPU::command_buffer_end(CommandBufferID p_cmd_buffer) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);

	// End any active render/compute pass.
	cmd->end_active_encoder();

	// Resolve any query pools that had timestamps written during this command buffer.
	for (uint32_t i = 0; i < cmd->written_query_pools.size(); i++) {
		WGQueryPool *pool = cmd->written_query_pools[i];
		if (!pool->readback_buffer) {
			continue;
		}

		// Ensure the readback buffer is in Unmapped state before encoding a copy to it.
		// The previous frame's mapAsync may still be pending if the GPU hasn't completed.
		// emdawnwebgpu does not reliably cancel pending maps via wgpuBufferUnmap, so we
		// check the actual state and skip this frame's resolve+copy if the buffer is stuck.
		WGPUBufferMapState map_state = wgpuBufferGetMapState(pool->readback_buffer);
		if (map_state != WGPUBufferMapState_Unmapped) {
			// Try to drain pending callbacks first.
			WGPUInstance inst = context_driver ? context_driver->get_instance() : nullptr;
			if (inst) {
				wgpuInstanceProcessEvents(inst);
			}
			map_state = wgpuBufferGetMapState(pool->readback_buffer);

			if (map_state != WGPUBufferMapState_Unmapped) {
				wgpuBufferUnmap(pool->readback_buffer);
				if (inst) {
					wgpuInstanceProcessEvents(inst);
				}
				map_state = wgpuBufferGetMapState(pool->readback_buffer);
			}

			if (map_state != WGPUBufferMapState_Unmapped) {
				// Buffer is permanently stuck — skip resolve+copy to avoid validation error.
				pool->readback_pending = false;
				continue;
			}
		}
		pool->readback_pending = false;

		wgpuCommandEncoderResolveQuerySet(cmd->encoder, pool->handle, 0, pool->count, pool->resolve_buffer, 0);
		uint64_t byte_size = sizeof(uint64_t) * pool->count;
		wgpuCommandEncoderCopyBufferToBuffer(cmd->encoder, pool->resolve_buffer, 0, pool->readback_buffer, 0, byte_size);
		pool->readback_pending = true;
	}

	// Finish the command encoder.
	if (cmd->encoder) {
		cmd->finished_buffer = wgpuCommandEncoderFinish(cmd->encoder, nullptr);
		wgpuCommandEncoderRelease(cmd->encoder);
		cmd->encoder = nullptr;
	}
}

void RenderingDeviceDriverWebGPU::command_buffer_execute_secondary(CommandBufferID p_cmd_buffer, VectorView<CommandBufferID> p_secondary_cmd_buffers) {
	// No-op: WebGPU has no secondary command buffers.
}

// =============================================================================
// SWAP CHAIN
// =============================================================================

RDD::SwapChainID RenderingDeviceDriverWebGPU::swap_chain_create(RenderingContextDriver::SurfaceID p_surface) {
	WGSwapChain *sc = new WGSwapChain();
	sc->surface = context_driver->surface_get_handle(p_surface);
	sc->surface_id = p_surface;
	sc->format = WGPUTextureFormat_BGRA8Unorm; // Standard format for browser canvas.

	// Create a render pass descriptor for this swap chain.
	// Used by swap_chain_get_render_pass() so the RD layer can create compatible pipelines.
	WGRenderPass *rp = new WGRenderPass();
	RDD::Attachment att;
	att.format = DATA_FORMAT_B8G8R8A8_UNORM;
	att.samples = TEXTURE_SAMPLES_1;
	att.load_op = ATTACHMENT_LOAD_OP_CLEAR;
	att.store_op = ATTACHMENT_STORE_OP_STORE;
	att.stencil_load_op = ATTACHMENT_LOAD_OP_DONT_CARE;
	att.stencil_store_op = ATTACHMENT_STORE_OP_DONT_CARE;
	att.initial_layout = TEXTURE_LAYOUT_UNDEFINED;
	att.final_layout = TEXTURE_LAYOUT_UNDEFINED;
	rp->attachments.push_back(att);

	WGRenderPass::SubpassInfo subpass;
	RDD::AttachmentReference color_ref;
	color_ref.attachment = 0;
	color_ref.layout = TEXTURE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	subpass.color_references.push_back(color_ref);
	rp->subpasses.push_back(subpass);
	rp->is_swap_chain_pass = true;
	sc->render_pass = rp;

	return SwapChainID(sc);
}

Error RenderingDeviceDriverWebGPU::swap_chain_resize(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, uint32_t p_desired_framebuffer_count) {
	WGSwapChain *sc = (WGSwapChain *)(p_swap_chain.id);
	ERR_FAIL_NULL_V(sc, ERR_INVALID_PARAMETER);
	ERR_FAIL_COND_V(sc->surface == nullptr, ERR_INVALID_PARAMETER);

	uint32_t width = context_driver->surface_get_width(sc->surface_id);
	uint32_t height = context_driver->surface_get_height(sc->surface_id);
	if (width == 0 || height == 0) {
		return ERR_SKIP; // Canvas not yet sized.
	}

	// If previously configured, unconfigure first to reconfigure with new dimensions.
	if (sc->configured) {
		wgpuSurfaceUnconfigure(sc->surface);
		sc->configured = false;
	}

	WGPUSurfaceConfiguration config = {};
	config.device = device;
	config.format = sc->format;
	config.usage = WGPUTextureUsage_RenderAttachment;
	config.alphaMode = WGPUCompositeAlphaMode_Opaque;
#ifdef __EMSCRIPTEN__
	config.presentMode = WGPUPresentMode_Fifo; // Browser always vsyncs via requestAnimationFrame.
#else
	config.presentMode = context_driver->surface_get_vsync_mode(sc->surface_id) == DisplayServerEnums::VSYNC_DISABLED ? WGPUPresentMode_Immediate : WGPUPresentMode_Fifo;
#endif
	config.width = width;
	config.height = height;
	wgpuSurfaceConfigure(sc->surface, &config);

	// Uncaptured error listener + monkey patches are installed in initialize().

	sc->width = width;
	sc->height = height;
	sc->configured = true;
	// Clear the needs_resize flag so swap_chain_acquire_framebuffer doesn't
	context_driver->surface_set_needs_resize(sc->surface_id, false);
	return OK;
}

RDD::FramebufferID RenderingDeviceDriverWebGPU::swap_chain_acquire_framebuffer(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, bool &r_resize_required) {
	WGSwapChain *sc = (WGSwapChain *)(p_swap_chain.id);
	ERR_FAIL_NULL_V(sc, FramebufferID());
	if (!sc->configured || context_driver->surface_get_needs_resize(sc->surface_id)) {
		// Not yet sized or surface dimensions changed — request a resize.
		if (!sc->configured) {
			print_verbose("WebGPU: swap_chain_acquire_framebuffer: not configured, requesting resize");
		}
		r_resize_required = true;
		return FramebufferID();
	}

	// Release resources from the previous frame.
	if (sc->current_framebuffer) {
		delete sc->current_framebuffer;
		sc->current_framebuffer = nullptr;
	}
	if (sc->current_view) {
		wgpuTextureViewRelease(sc->current_view);
		sc->current_view = nullptr;
	}
	if (sc->current_texture) {
		wgpuTextureRelease(sc->current_texture);
		sc->current_texture = nullptr;
	}

	// Acquire the next swap chain texture.
	WGPUSurfaceTexture surface_texture = {};
	wgpuSurfaceGetCurrentTexture(sc->surface, &surface_texture);

	// Diagnostic: log surface texture status for the first few frames.
	static int _st_log = 0;
	if (_st_log < 10) {
		WEBGPU_DIAG({ console.log('[SURFACE] status=' + $0 + ' texture=' + ($1 ? 'valid' : 'NULL')); }, (int)surface_texture.status, (int)(surface_texture.texture != nullptr));
		_st_log++;
	}

	if (surface_texture.status == WGPUSurfaceGetCurrentTextureStatus_Lost) {
		ERR_PRINT_ONCE("WebGPU: surface lost — device or surface is no longer usable.");
		return FramebufferID();
	}

	if (surface_texture.status == WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal ||
			surface_texture.status == WGPUSurfaceGetCurrentTextureStatus_Outdated) {
		WARN_PRINT_ONCE(vformat("WebGPU: wgpuSurfaceGetCurrentTexture: resize-needed status=%d", (int)surface_texture.status));
		r_resize_required = true;
		return FramebufferID();
	}
	if (surface_texture.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal) {
		WARN_PRINT_ONCE(vformat("WebGPU: wgpuSurfaceGetCurrentTexture: unexpected status=%d", (int)surface_texture.status));
		return FramebufferID();
	}

	sc->current_texture = surface_texture.texture;

	// Get actual surface texture dimensions. On web, wgpuSurfaceConfigure may be called
	// with OS physical-pixel dimensions (e.g. 1152×648 on HiDPI), but the browser canvas
	// may be CSS-sized (e.g. 756×417). wgpuTextureGetWidth gives the real GPU texture size.
	uint32_t actual_w = wgpuTextureGetWidth(sc->current_texture);
	uint32_t actual_h = wgpuTextureGetHeight(sc->current_texture);
	if (actual_w != sc->width || actual_h != sc->height) {
		WARN_PRINT_ONCE(vformat("WebGPU: surface texture (%d x %d) differs from configured (%d x %d) — using actual size",
				actual_w, actual_h, sc->width, sc->height));
		sc->width = actual_w;
		sc->height = actual_h;
		// Sync the context driver's stored surface dimensions so that screen_get_width/height
		// (used by the blit dst_rect normalization) returns the actual canvas size, not the
		// configured HiDPI physical-pixel size. Without this, the blit only covers a fraction
		// of the swap chain surface.
		context_driver->surface_set_size(sc->surface_id, actual_w, actual_h);
	}

	// Create a view for this frame's swap chain texture.
	WGPUTextureViewDescriptor view_desc = {};
	view_desc.format = sc->format;
	view_desc.dimension = WGPUTextureViewDimension_2D;
	view_desc.baseMipLevel = 0;
	view_desc.mipLevelCount = 1;
	view_desc.baseArrayLayer = 0;
	view_desc.arrayLayerCount = 1;
	view_desc.aspect = WGPUTextureAspect_All;
	sc->current_view = wgpuTextureCreateView(sc->current_texture, &view_desc);
	ERR_FAIL_COND_V(sc->current_view == nullptr, FramebufferID());

	// Wrap in a WGFramebuffer. The WGTexture pointer is null since we manage
	// the texture lifetime through the swap chain, not the framebuffer.
	WGFramebuffer *fb = new WGFramebuffer();
	fb->render_pass = sc->render_pass;
	fb->width = sc->width;
	fb->height = sc->height;
	fb->attachments.push_back(nullptr);
	fb->attachment_views.push_back(sc->current_view);
	sc->current_framebuffer = fb;

	r_resize_required = false;
	return FramebufferID(fb);
}

RDD::RenderPassID RenderingDeviceDriverWebGPU::swap_chain_get_render_pass(SwapChainID p_swap_chain) {
	WGSwapChain *sc = (WGSwapChain *)(p_swap_chain.id);
	ERR_FAIL_NULL_V(sc, RenderPassID());
	return RenderPassID(sc->render_pass);
}

RDD::DataFormat RenderingDeviceDriverWebGPU::swap_chain_get_format(SwapChainID p_swap_chain) {
	WGSwapChain *sc = (WGSwapChain *)(p_swap_chain.id);
	ERR_FAIL_NULL_V(sc, DATA_FORMAT_MAX);
	return _wgpu_to_data_format(sc->format);
}

void RenderingDeviceDriverWebGPU::swap_chain_free(SwapChainID p_swap_chain) {
	WGSwapChain *sc = (WGSwapChain *)(p_swap_chain.id);
	ERR_FAIL_NULL(sc);
	if (sc->current_framebuffer) {
		delete sc->current_framebuffer;
	}
	if (sc->current_view) {
		wgpuTextureViewRelease(sc->current_view);
	}
	if (sc->current_texture) {
		wgpuTextureRelease(sc->current_texture);
	}
	if (sc->render_pass) {
		delete sc->render_pass;
	}
	if (sc->surface && sc->configured) {
		wgpuSurfaceUnconfigure(sc->surface);
	}
	delete sc;
}

// =============================================================================
// FRAMEBUFFER
// =============================================================================

RDD::FramebufferID RenderingDeviceDriverWebGPU::framebuffer_create(RenderPassID p_render_pass, VectorView<TextureID> p_attachments, uint32_t p_width, uint32_t p_height) {
	WGFramebuffer *fb = new WGFramebuffer();
	fb->render_pass = (WGRenderPass *)(p_render_pass.id);
	fb->width = p_width;
	fb->height = p_height;

	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		WGTexture *tex = (WGTexture *)(p_attachments[i].id);
		fb->attachments.push_back(tex);
		fb->attachment_views.push_back(tex ? tex->default_view : nullptr);
	}

	return FramebufferID(fb);
}

void RenderingDeviceDriverWebGPU::framebuffer_free(FramebufferID p_framebuffer) {
	WGFramebuffer *fb = (WGFramebuffer *)(p_framebuffer.id);
	delete fb;
}

// =============================================================================
// SHADER
// =============================================================================

// Helper: map Godot stage mask bits to WGPUShaderStage visibility flags.
// After Tint processing (comparison splitting, type changes), the WGSL shader
// may reference bindings in stages not predicted by the original SPIR-V reflection.
// To avoid visibility mismatches, OR in both Vertex and Fragment for any render
// shader that uses either stage. Compute stays separate.
static WGPUShaderStage _stages_to_wgpu_visibility(uint32_t p_stage_mask) {
	WGPUShaderStage vis = WGPUShaderStage_None;
	bool has_render = (p_stage_mask & ((1u << RDD::SHADER_STAGE_VERTEX) | (1u << RDD::SHADER_STAGE_FRAGMENT) | (1u << RDD::SHADER_STAGE_TESSELATION_CONTROL) | (1u << RDD::SHADER_STAGE_TESSELATION_EVALUATION))) != 0;
	if (has_render) {
		vis = (WGPUShaderStage)(WGPUShaderStage_Vertex | WGPUShaderStage_Fragment);
	}
	if (p_stage_mask & (1u << RDD::SHADER_STAGE_COMPUTE)) {
		vis = (WGPUShaderStage)(vis | WGPUShaderStage_Compute);
	}
	return vis;
}

RDD::ShaderID RenderingDeviceDriverWebGPU::shader_create_from_container(const Ref<RenderingShaderContainer> &p_shader_container, const Vector<ImmutableSampler> &p_immutable_samplers) {
	Ref<RenderingShaderContainerWebGPU> wg_container = p_shader_container;
	ERR_FAIL_COND_V(wg_container.is_null(), ShaderID());

	WGShader *shader = new WGShader();
	shader->name = String(p_shader_container->shader_name.ptr());
	// ShaderRD creates every enabled variant when loading a material. Keep the
	// compressed container until this variant actually supplies a uniform set or
	// pipeline; translating all of them defeats the renderer's pipeline warmup.
	shader->pending_container = p_shader_container;
	return ShaderID(shader);
}

// A layout is shared by every specialization. Derive storage access from source
// qualifiers before Tint freezes constants and prunes inactive declarations.
// Unqualified images conservatively remain read/write; explicit writeonly images
// never acquire a sampled shadow merely because another binding needs one.
static void _collect_storage_access_contract(const PackedByteArray &p_spirv, const HashSet<uint32_t> &p_storage_bindings, HashMap<uint32_t, WGPUStorageTextureAccess> &r_access) {
	struct Decorations {
		uint32_t set = UINT32_MAX;
		uint32_t binding = UINT32_MAX;
		bool nonreadable = false;
		bool nonwritable = false;
	};
	HashMap<uint32_t, Decorations> decorations;
	HashMap<uint32_t, uint32_t> underlying_type;
	struct GroupTarget {
		uint32_t group;
		uint32_t target;
	};
	LocalVector<GroupTarget> groups;
	const uint32_t words = p_spirv.size() / 4;
	auto word = [&](uint32_t p_index) { return decode_uint32(p_spirv.ptr() + p_index * 4); };
	for (uint32_t pos = 5; pos < words;) {
		const uint32_t count = word(pos) >> 16;
		const uint32_t op = word(pos) & 0xffff;
		if (!count || count > words - pos) {
			break;
		}
		if (op == 71 /* OpDecorate */ && count >= 3) {
			Decorations &d = decorations[word(pos + 1)];
			const uint32_t decoration = word(pos + 2);
			if (decoration == 24 /* NonWritable */) {
				d.nonwritable = true;
			}
			if (decoration == 25 /* NonReadable */) {
				d.nonreadable = true;
			}
			if (count >= 4 && decoration == 33 /* Binding */) {
				d.binding = word(pos + 3);
			}
			if (count >= 4 && decoration == 34 /* DescriptorSet */) {
				d.set = word(pos + 3);
			}
		} else if (op == 74 /* OpGroupDecorate */ && count >= 3) {
			for (uint32_t i = 2; i < count; i++) {
				groups.push_back({ word(pos + 1), word(pos + i) });
			}
		} else if (op == 59 /* OpVariable */ && count >= 4) {
			underlying_type[word(pos + 2)] = word(pos + 1);
		} else if (op == 32 /* OpTypePointer */ && count >= 4) {
			underlying_type[word(pos + 1)] = word(pos + 3);
		} else if ((op == 28 /* OpTypeArray */ || op == 29 /* OpTypeRuntimeArray */) && count >= 3) {
			underlying_type[word(pos + 1)] = word(pos + 2);
		}
		pos += count;
	}
	for (const GroupTarget &group : groups) {
		const Decorations *source = decorations.getptr(group.group);
		if (!source) {
			continue;
		}
		const Decorations copy = *source;
		Decorations &target = decorations[group.target];
		if (copy.set != UINT32_MAX) {
			target.set = copy.set;
		}
		if (copy.binding != UINT32_MAX) {
			target.binding = copy.binding;
		}
		target.nonreadable |= copy.nonreadable;
		target.nonwritable |= copy.nonwritable;
	}
	for (const KeyValue<uint32_t, Decorations> &entry : decorations) {
		const Decorations &d = entry.value;
		if (d.set == UINT32_MAX || d.binding == UINT32_MAX) {
			continue;
		}
		const uint32_t godot_key = (d.set << 16) | d.binding;
		if (!p_storage_bindings.has(godot_key)) {
			continue;
		}
		bool nonreadable = d.nonreadable;
		bool nonwritable = d.nonwritable;
		uint32_t type = entry.key;
		for (uint32_t depth = 0; depth < 16; depth++) {
			const uint32_t *next = underlying_type.getptr(type);
			if (!next) {
				break;
			}
			type = *next;
			const Decorations *type_decorations = decorations.getptr(type);
			if (type_decorations) {
				nonreadable |= type_decorations->nonreadable;
				nonwritable |= type_decorations->nonwritable;
			}
		}
		WGPUStorageTextureAccess access = nonwritable ? WGPUStorageTextureAccess_ReadOnly : (nonreadable ? WGPUStorageTextureAccess_WriteOnly : WGPUStorageTextureAccess_ReadWrite);
		const uint32_t key = (d.set << 16) | (d.binding * 2);
		const WGPUStorageTextureAccess *previous = r_access.getptr(key);
		if (previous && *previous != access) {
			access = WGPUStorageTextureAccess_ReadWrite;
		}
		r_access[key] = access;
	}
}

void RenderingDeviceDriverWebGPU::_lower_storage_texture_access(char *&r_wgsl, const HashMap<uint32_t, WGPUStorageTextureAccess> &p_contract,
		HashMap<uint32_t, uint32_t> *r_splits, HashSet<uint32_t> *r_sampled_reads, HashMap<uint32_t, WGPUTextureFormat> *r_formats) const {
	if (!strstr(r_wgsl, "texture_storage_")) {
		return;
	}
	struct StorageDeclaration {
		uint32_t group, binding;
		String declaration, variable, dimension, format;
		WGPUStorageTextureAccess access;
		WGPUTextureFormat texture_format;
	};
	LocalVector<StorageDeclaration> declarations;
	const char *scan = r_wgsl;
	while ((scan = strstr(scan, "@group("))) {
		unsigned int group = 0, binding = 0;
		if (!parse_group_binding(scan, group, binding)) {
			scan++;
			continue;
		}
		const char *end = strchr(scan, ';');
		if (!end) {
			break;
		}
		const char *type = _find_before(scan, end, "texture_storage_");
		const char *variable = type ? _find_before(scan, type, "var ") : nullptr;
		const char *colon = variable ? strchr(variable, ':') : nullptr;
		const char *angle = type ? _find_before(type, end, "<") : nullptr;
		const char *comma = angle ? _find_before(angle, end, ",") : nullptr;
		const char *close = comma ? _find_before(comma, end, ">") : nullptr;
		if (variable && colon && colon < type && comma && close) {
			StorageDeclaration declaration;
			declaration.group = group;
			declaration.binding = binding;
			declaration.declaration = String::utf8(scan, end + 1 - scan);
			declaration.variable = String::utf8(variable + 4, colon - variable - 4).strip_edges();
			declaration.dimension = String::utf8(type, angle - type);
			declaration.format = String::utf8(angle + 1, comma - angle - 1).strip_edges();
			declaration.texture_format = _wgsl_storage_format_from_name(angle + 1, comma);
			const String access = String::utf8(comma + 1, close - comma - 1).strip_edges();
			declaration.access = access == "read_write" ? WGPUStorageTextureAccess_ReadWrite : (access == "read" ? WGPUStorageTextureAccess_ReadOnly : WGPUStorageTextureAccess_WriteOnly);
			const WGPUStorageTextureAccess original_access = declaration.access;
			if (const WGPUStorageTextureAccess *contract = p_contract.getptr((group << 16) | binding)) {
				declaration.access = *contract;
			}
			if (declaration.access != original_access ||
					(declaration.access == WGPUStorageTextureAccess_ReadWrite && !_supports_rw_storage_format(declaration.texture_format)) ||
					(declaration.access == WGPUStorageTextureAccess_ReadOnly && !has_rw_storage_textures)) {
				declarations.push_back(declaration);
			}
		}
		scan = end + 1;
	}
	if (declarations.is_empty()) {
		return;
	}
	String source(r_wgsl);
	for (const StorageDeclaration &declaration : declarations) {
		const uint32_t key = (declaration.group << 16) | declaration.binding;
		const bool split = declaration.access == WGPUStorageTextureAccess_ReadWrite && !_supports_rw_storage_format(declaration.texture_format);
		const bool sampled = declaration.access == WGPUStorageTextureAccess_ReadOnly && !has_rw_storage_textures;
		const String component = declaration.format.contains("uint") ? "u32" : (declaration.format.contains("sint") ? "i32" : "f32");
		const String sampled_type = declaration.dimension.replace("texture_storage_", "texture_") + "<" + component + ">";
		const String access = split || declaration.access == WGPUStorageTextureAccess_WriteOnly ? "write" : (declaration.access == WGPUStorageTextureAccess_ReadOnly ? "read" : "read_write");
		String replacement = "@group(" + itos(declaration.group) + ") @binding(" + itos(declaration.binding) + ") var " + declaration.variable + ": ";
		replacement += sampled ? sampled_type : declaration.dimension + "<" + declaration.format + ", " + access + ">";
		replacement += ";";
		String read_variable = declaration.variable;
		if (split) {
			read_variable += "_rw_in";
			replacement += "\n@group(" + itos(declaration.group) + ") @binding(" + itos(declaration.binding + 1) + ") var " + read_variable + ": " + sampled_type + ";";
			if (r_splits) {
				(*r_splits)[key] = declaration.binding + 1;
			}
			if (r_formats) {
				(*r_formats)[key + 1] = declaration.texture_format;
			}
		}
		if (sampled && r_sampled_reads) {
			r_sampled_reads->insert(key);
		}
		if (r_formats) {
			(*r_formats)[key] = declaration.texture_format;
		}
		source = source.replace(declaration.declaration, replacement);
		if (!split && !sampled) {
			continue;
		}
		// Match the complete first argument, not an identifier prefix. Only
		// textureLoad needs the extra mip argument; dimensions/store stay valid.
		const String search = "textureLoad(" + declaration.variable + ",";
		int64_t pos = 0;
		while ((pos = source.find(search, pos)) != -1) {
			const int64_t begin = pos + String("textureLoad(").length();
			source = source.substr(0, begin) + read_variable + source.substr(begin + declaration.variable.length());
			int nesting = 1;
			int64_t end = begin + read_variable.length();
			for (; end < source.length(); end++) {
				if (source[end] == '(') {
					nesting++;
				}
				if (source[end] == ')' && --nesting == 0) {
					break;
				}
			}
			if (end == source.length()) {
				break;
			}
			source = source.substr(0, end) + ", 0" + source.substr(end);
			pos = end + 4;
		}
	}
	const CharString converted = source.utf8();
	free(r_wgsl);
	r_wgsl = (char *)malloc(converted.length() + 1);
	memcpy(r_wgsl, converted.get_data(), converted.length() + 1);
}

bool RenderingDeviceDriverWebGPU::_ensure_shader_layout(WGShader *shader) {
	if (shader->pipeline_layout) {
		return true;
	}
	if (shader->pending_container.is_null()) {
		return false; // A previous initialization attempt failed.
	}

	Ref<RenderingShaderContainer> p_shader_container = shader->pending_container;
	shader->pending_container.unref(); // Also release the source after a failed attempt.
	Ref<RenderingShaderContainerWebGPU> wg_container = p_shader_container;
	RenderingDeviceCommons::ShaderReflection shader_refl = p_shader_container->get_shader_reflection();
	shader->push_constant_bind_group = wg_container->get_push_constant_bind_group();
	shader->push_constant_binding = wg_container->get_push_constant_binding();
	shader->push_constant_size = shader_refl.push_constant_size;

	print_verbose(vformat("WebGPU: initializing shader '%s' (%d stages, push_const_size=%d)", shader->name, (int)p_shader_container->shaders.size(), (int)shader_refl.push_constant_size));

	String error_text;

	// Maps (set_index << 16 | binding) to the WGSL texture view dimension detected from Tint output.
	// Used so SAMPLER_WITH_TEXTURE and TEXTURE BGL entries get the correct viewDimension.
	HashMap<uint32_t, WGPUTextureViewDimension> wgsl_tex_dims;

	// Maps (set_index << 16 | binding) → true if the WGSL storage buffer is read-only (var<storage, read>),
	// false if read-write (var<storage, read_write>). Used to correctly set BGL buffer type for SSBOs.
	HashMap<uint32_t, bool> wgsl_ssbo_readonly;

	// Maps (set_index << 16 | binding) → storage texture access mode detected from Tint WGSL output.
	// Tint emits: texture_storage_2d<format, write/read/read_write>. Used for IMAGE BGL entries.
	HashMap<uint32_t, WGPUStorageTextureAccess> wgsl_storage_tex_access;

	// Maps (set_index << 16 | binding) → storage texture format (from WGSL scan). Used for IMAGE BGL entries.
	HashMap<uint32_t, WGPUTextureFormat> wgsl_storage_tex_format;

	// Maps (set_index << 16 | binding) → true if Tint output has var<uniform> (e.g. for texture buffers).
	HashMap<uint32_t, bool> wgsl_is_uniform;

	// Maps (set_index << 16 | binding) → true if the WGSL has texture_depth_* at this binding.
	HashMap<uint32_t, bool> wgsl_is_depth_texture;

	// Maps (set_index << 16 | binding) → true if the WGSL has sampler_comparison at this binding.
	HashMap<uint32_t, bool> wgsl_is_comparison_sampler;

	// Maps (set_index << 16 | binding) → true if the WGSL has texture_multisampled_*
	// or texture_depth_multisampled_* at this binding. Used so BGL entries set
	// texture.multisampled=true to match sampler2DMS (GLSL) bindings.
	HashMap<uint32_t, bool> wgsl_is_multisampled_texture;

	// Maps (set_index << 16 | binding) → the component type the WGSL declares for
	// this sampled texture (the "i32" in texture_2d<i32>). The BGL entry must match
	// it exactly or pipeline creation fails; the Godot texture format is not a
	// reliable stand-in, because Godot binds integer data through float formats.
	HashMap<uint32_t, WGPUTextureSampleType> wgsl_tex_sample_types;

	// Depth alias bindings: Tint splits mixed-usage depth textures into two globals
	// (one Depth at binding B, one Float alias at binding B+1). Track (set,B+1) pairs
	// so we can add extra BGL and bind group entries.
	// Maps (set_index << 16 | alias_binding) → depth_binding (the adjacent depth texture).
	HashMap<uint32_t, uint32_t> wgsl_depth_alias_bindings;

	// Maps (set_index << 16 | binding) → WGPUShaderStage bitmask of stages that actually
	// declare this storage buffer binding in their WGSL.  Used to set per-stage visibility
	// so fragment-only storage buffers don't consume vertex buffer slots on Metal.
	// Firefox/wgpu enforces Metal's limit of 8 storage buffers per shader stage.
	HashMap<uint32_t, uint32_t> wgsl_buffer_stages;

	// Maps (set_index << 16 | wgsl_binding) → WGPUShaderStage bitmask of the stages
	// whose WGSL actually declares that binding. Tint prunes bindings an entry point
	// cannot reach, so this is the true per-stage usage - reflection over-reports it.
	// Needed for WebGPU's per-stage resource limits: Godot's Forward Mobile scene
	// shader has 18 samplers, over the 16-per-stage cap, but the vertex stage uses
	// almost none of them.
	HashMap<uint32_t, uint32_t> wgsl_binding_stages;

	// Bindings preprocessing removed from every stage of this shader.
	HashSet<uint32_t> wgsl_unused_bindings;

	// Samplers this shader uses to read a depth texture without comparison.
	HashSet<uint32_t> wgsl_depth_paired_samplers;

	// (set << 16 | binding) in Godot's numbering -> WGPUShaderStage mask of the
	// stages that can reach it, from the pre-specialization SPIR-V analysis.
	HashMap<uint32_t, uint32_t> godot_binding_stages;
	// Image types per binding, also from the pre-specialization SPIR-V.
	HashMap<uint32_t, spirv_preprocess::ImageBindingInfo> godot_binding_images;
	bool any_stage_analyzed = false;
	bool source_image_formats_loaded = false;
	HashSet<uint32_t> sampled_usage_analyzed;
	HashSet<uint32_t> sampled_usage_filtering;

	// Read-write storage texture splits: maps (set << 16 | write_binding) → shadow_read_binding.
	// Populated when readonly-and-readwrite-storage-textures is unavailable.
	HashMap<uint32_t, uint32_t> wgsl_rw_storage_splits;

	// Read-only storage texture → sampled texture conversions.
	// Set of (set << 16 | binding) keys for read-only storage textures converted to texture_2d.
	HashSet<uint32_t> wgsl_read_storage_to_sampled;

	// --- Translate and reflect each stage; GPU modules are created on demand ---
	bool detected_override_declarations = false;
	Vector<RenderingShaderContainer::Shader> &stage_shaders = p_shader_container->shaders;
	for (int i = 0; i < stage_shaders.size(); i++) {
		const RenderingShaderContainer::Shader &s = stage_shaders[i];

		if (s.code_compressed_bytes.is_empty()) {
			error_text = "WebGPU: empty SPIR-V for shader stage.";
			break;
		}
		const uint32_t compression_flags = s.code_compression_flags;
		const uint32_t supported_compression_flags = RenderingShaderContainer::COMPRESSION_FLAG_ZSTD |
				RenderingShaderContainerWebGPU::COMPRESSION_FLAG_SMOLV;
		if (compression_flags & ~supported_compression_flags) {
			error_text = "WebGPU: unsupported SPIR-V compression flags.";
			break;
		}
		if ((compression_flags & RenderingShaderContainer::COMPRESSION_FLAG_ZSTD) &&
				(compression_flags & RenderingShaderContainerWebGPU::COMPRESSION_FLAG_SMOLV)) {
			error_text = "WebGPU: combined Zstd and SMOL-V SPIR-V compression is unsupported.";
			break;
		}

		PackedByteArray spv_bytes;
		if (compression_flags == RenderingShaderContainerWebGPU::COMPRESSION_FLAG_SMOLV) {
			if (s.code_decompressed_size == 0) {
				error_text = "WebGPU: SMOL-V SPIR-V has no decompressed size.";
				break;
			}

			const size_t decoded_size = smolv::GetDecodedBufferSize(
					s.code_compressed_bytes.ptr(), s.code_compressed_bytes.size());
			if (decoded_size == 0 || decoded_size != size_t(s.code_decompressed_size) || decoded_size % sizeof(uint32_t) != 0) {
				error_text = "WebGPU: invalid SMOL-V SPIR-V size.";
				break;
			}

			spv_bytes.resize(s.code_decompressed_size);
			if (!smolv::Decode(s.code_compressed_bytes.ptr(), s.code_compressed_bytes.size(), spv_bytes.ptrw(), decoded_size)) {
				error_text = vformat("WebGPU: failed to decode SMOL-V for shader stage %d.", (int)s.shader_stage);
				break;
			}
		} else if (s.code_decompressed_size > 0) {
			if (compression_flags == 0 && s.code_compressed_bytes.size() != s.code_decompressed_size) {
				error_text = "WebGPU: uncompressed SPIR-V size does not match its container header.";
				break;
			}
			spv_bytes.resize(s.code_decompressed_size);
			const bool decompressed = p_shader_container->decompress_code(s.code_compressed_bytes.ptr(),
					s.code_compressed_bytes.size(), compression_flags, spv_bytes.ptrw(), spv_bytes.size());
			if (!decompressed) {
				error_text = vformat("WebGPU: failed to decompress SPIR-V for shader stage %d.", (int)s.shader_stage);
				break;
			}
		} else {
			// Shader caches written before stage compression contain raw SPIR-V.
			if (compression_flags != 0) {
				error_text = "WebGPU: compressed SPIR-V has no decompressed size.";
				break;
			}
			spv_bytes = s.code_compressed_bytes;
		}
		if (spv_bytes.size() % 4 != 0) {
			error_text = "WebGPU: SPIR-V size must be a multiple of 4.";
			break;
		}

		// Store raw SPIR-V for potential re-conversion with specialization constants.
		shader->stage_spirv[(int)s.shader_stage] = spv_bytes;
		const uint64_t spv_hash = _spv_cache_hash(spv_bytes.ptr(), (int)spv_bytes.size());

		// Work out which bindings this stage can reach, before specialization
		// constants are frozen so the answer holds for every specialized module
		// built from this shader later. Anisotropic sampler aliasing is applied
		// first because it is specialization-independent and removes bindings for
		// good - that is what gets the fragment stage under WebGPU's sampler cap.
		{
			// The deploy-time WGSL seed carries this source-SPIR-V analysis. Legacy
			// seeds and unseeded shaders compute it once per distinct stage and add it
			// to the same process cache before WGSL persistence can flush a record.
			_wgsl_disk_cache_load();
			SpvStageAnalysis analysis;
			bool has_analysis = false;
			{
				MutexLock lock(_wgsl_cache_mutex);
				const SpvStageAnalysis *cached = _spv_stage_analysis_cache.getptr(spv_hash);
				if (cached) {
					analysis = *cached;
					has_analysis = true;
				}
			}
			if (!has_analysis) {
				const Vector<uint8_t> raw = spirv_preprocess::alias_anisotropic_samplers(spv_bytes);
				spirv_preprocess::binding_image_info(raw, &analysis.binding_images);
				spirv_preprocess::reachable_binding_keys(raw, &analysis.reachable_binding_keys);
				MutexLock lock(_wgsl_cache_mutex);
				_spv_stage_analysis_cache.insert(spv_hash, analysis);
			}

			WGPUShaderStage this_stage = WGPUShaderStage_None;
			if (s.shader_stage == RDD::SHADER_STAGE_VERTEX) {
				this_stage = WGPUShaderStage_Vertex;
			} else if (s.shader_stage == RDD::SHADER_STAGE_FRAGMENT) {
				this_stage = WGPUShaderStage_Fragment;
			} else if (s.shader_stage == RDD::SHADER_STAGE_COMPUTE) {
				this_stage = WGPUShaderStage_Compute;
			}

			for (const KeyValue<uint32_t, spirv_preprocess::ImageBindingInfo> &kv : analysis.binding_images) {
				godot_binding_images.insert(kv.key, kv.value);
			}
			for (uint32_t key : analysis.reachable_binding_keys) {
				if (godot_binding_stages.has(key)) {
					godot_binding_stages[key] |= (uint32_t)this_stage;
				} else {
					godot_binding_stages.insert(key, (uint32_t)this_stage);
				}
			}
			any_stage_analyzed = true;
		}
	}

	if (!float32_filterable_supported && error_text.is_empty()) {
		// Analyze original modules as one contract, including helper aliases and
		// branches a later specialization can activate. Normal devices avoid
		// this analysis entirely; no persisted-cache schema change is needed.
		for (const PackedByteArray &raw : shader->stage_spirv) {
			if (raw.is_empty()) {
				continue;
			}
			if (!webgpu_collect_sampled_texture_usage(raw, sampled_usage_analyzed, sampled_usage_filtering)) {
				sampled_usage_analyzed.clear(); // Unknown source keeps filtering.
				break;
			}
		}
	}

	if (error_text.is_empty() && !shader_refl.specialization_constants.is_empty()) {
		HashSet<uint32_t> storage_bindings;
		for (int set = 0; set < shader_refl.uniform_sets.size(); set++) {
			for (const RenderingDeviceCommons::ShaderUniform &uniform : shader_refl.uniform_sets[set]) {
				const uint32_t key = (uint32_t(set) << 16) | uniform.binding;
				if (uniform.type == RDD::UNIFORM_TYPE_IMAGE && godot_binding_stages.has(key)) {
					storage_bindings.insert(key);
				}
			}
		}
		if (!storage_bindings.is_empty()) {
			for (const PackedByteArray &raw : shader->stage_spirv) {
				if (raw.is_empty()) {
					continue;
				}
				_collect_storage_access_contract(raw, storage_bindings, shader->storage_texture_access);
				// Legacy seed analysis lacks formats; use source for the complete
				// contract even when the default WGSL has no image declaration.
				spirv_preprocess::binding_image_info(raw, &godot_binding_images);
			}
			source_image_formats_loaded = true;
			for (const KeyValue<uint32_t, WGPUStorageTextureAccess> &contract : shader->storage_texture_access) {
				const uint32_t godot_key = (contract.key & 0xffff0000) | ((contract.key & 0xffff) / 2);
				const spirv_preprocess::ImageBindingInfo *info = godot_binding_images.getptr(godot_key);
				if (!info) {
					continue;
				}
				const WGPUTextureFormat format = _promote_storage_format(_spirv_storage_format(info->format));
				WGPUTextureViewDimension dimension = WGPUTextureViewDimension_2D;
				if (info->dim == 0) {
					dimension = WGPUTextureViewDimension_1D;
				}
				if (info->dim == 1 && info->arrayed) {
					dimension = WGPUTextureViewDimension_2DArray;
				}
				if (info->dim == 2) {
					dimension = WGPUTextureViewDimension_3D;
				}
				wgsl_storage_tex_format[contract.key] = format;
				wgsl_tex_dims[contract.key] = dimension;
				wgsl_storage_tex_access[contract.key] = contract.value;
				if (contract.value == WGPUStorageTextureAccess_ReadOnly && !has_rw_storage_textures) {
					wgsl_read_storage_to_sampled.insert(contract.key);
				} else if (contract.value == WGPUStorageTextureAccess_ReadWrite && !_supports_rw_storage_format(format)) {
					const uint32_t shadow_key = contract.key + 1;
					wgsl_rw_storage_splits[contract.key] = shadow_key & 0xffff;
					wgsl_storage_tex_access[contract.key] = WGPUStorageTextureAccess_WriteOnly;
					wgsl_storage_tex_format[shadow_key] = format;
					wgsl_tex_dims[shadow_key] = dimension;
				}
			}
		}
	}

	// Source contracts now include all stages. Translate each module against the
	// same access union so a later specialization cannot disagree with its layout.
	for (int i = 0; i < stage_shaders.size() && error_text.is_empty(); i++) {
		const RenderingShaderContainer::Shader &s = stage_shaders[i];
		const PackedByteArray &spv_bytes = shader->stage_spirv[(int)s.shader_stage];
		const uint64_t spv_hash = _spv_cache_hash(spv_bytes.ptr(), (int)spv_bytes.size());

		// emdawnwebgpu does NOT support WGPUShaderSourceSPIRV — it's a thin wrapper
		// around the browser's WebGPU API which only accepts WGSL.
		// We convert SPIR-V → WGSL at runtime using Tint (C++, linked directly).
		// Many shader stages share SPIR-V bytes; _spv_to_wgsl_cached looks up a
		// process-lifetime cache before invoking Tint (see helper definition).
		char *wgsl_str = _spv_to_wgsl_cached_hashed(spv_bytes.ptr(), (int)spv_bytes.size(), spv_hash);

		if (wgsl_str == nullptr) {
			// Name the shader: the Tint diagnostic above says what is wrong but not
			// which of the ~150 built-in shaders it came from, and reproducing it
			// offline against tint_convert_cli needs that name.
			error_text = vformat("WebGPU: SPIR-V→WGSL conversion failed for shader '%s' stage %d.", shader->name, (int)s.shader_stage);
			break;
		}

		// DEPTH_ALIAS parsing removed — depth=2 images are now depth=1 in SPIR-V,
		// and a single texture_depth_2d variable handles both sampling modes.

		_remap_unsupported_wgsl_storage_formats(wgsl_str);

		// Vertex storage access is validated structurally by tint_wrapper before
		// WGSL is cached, shared by native/runtime/baking/specialization paths.

		// Chrome doesn't support the 'sized_binding_array' WGSL language feature.
		// Tint converts GLSL sampler arrays like "sampler2DArray tex[N]" to
		// "binding_array<texture_2d_array<f32>, N>" in WGSL. Fix: replace
		// "binding_array<T, N>" with just "T", and fix "varname[expr]" → "varname".
		// For N>1 (e.g. lightmap_textures[16]), this degrades to single-element
		// access — acceptable on web where multi-lightmap scenes are rare.
		if (strstr(wgsl_str, "binding_array<")) {
			String ws(wgsl_str);
			Vector<String> binding_array_vars;
			int64_t search_from = 0;
			while (true) {
				int64_t ba_pos = ws.find(": binding_array<", search_from);
				if (ba_pos == -1) {
					break;
				}
				int64_t inner_start = ba_pos + (int64_t)strlen(": binding_array<");
				int depth = 1;
				int64_t p = inner_start;
				int64_t ws_len = (int64_t)ws.length();
				while (p < ws_len && depth > 0) {
					char32_t c = ws[p];
					if (c == '<') {
						depth++;
					} else if (c == '>') {
						depth--;
					}
					p++;
				}
				// ws[inner_start .. p-2] = "TYPE, COUNT"
				String inner = ws.substr(inner_start, p - 1 - inner_start);
				int64_t last_comma = inner.rfind(",");
				if (last_comma == -1) {
					search_from = p;
					continue;
				}
				String type_part = inner.substr(0, last_comma).strip_edges();
				{
					// Extract variable name (identifier immediately before the ':')
					int64_t name_end = ba_pos;
					while (name_end > 0 && ws[name_end - 1] == ' ') {
						name_end--;
					}
					int64_t name_start = name_end;
					while (name_start > 0) {
						char32_t c = ws[name_start - 1];
						if (c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
							name_start--;
						} else {
							break;
						}
					}
					String var_name = ws.substr(name_start, name_end - name_start);
					if (!var_name.is_empty()) {
						binding_array_vars.push_back(var_name);
					}
					// Replace ": binding_array<TYPE, N>" with ": TYPE"
					String new_type = ": " + type_part;
					ws = ws.substr(0, ba_pos) + new_type + ws.substr(p);
					search_from = ba_pos + (int64_t)new_type.length();
				}
			}
			// Replace VAR_NAME[any_expr] with VAR_NAME for all unwrapped binding arrays.
			// Tint may use a variable index (e.g. varname[_e889]) not just varname[0].
			for (const String &var : binding_array_vars) {
				int64_t vlen = (int64_t)var.length();
				int64_t search_pos = 0;
				while (true) {
					String needle = var + "[";
					int64_t idx_pos = ws.find(needle, search_pos);
					if (idx_pos == -1) {
						break;
					}
					// Ensure 'var' is not a suffix of a longer identifier
					if (idx_pos > 0) {
						char32_t before = ws[idx_pos - 1];
						if (before == '_' || (before >= 'a' && before <= 'z') || (before >= 'A' && before <= 'Z') || (before >= '0' && before <= '9')) {
							search_pos = idx_pos + 1;
							continue;
						}
					}
					// Scan past the matching ']'
					int64_t p = idx_pos + vlen + 1; // skip var + '['
					int depth = 1;
					int64_t ws_len2 = (int64_t)ws.length();
					while (p < ws_len2 && depth > 0) {
						if (ws[p] == '[') {
							depth++;
						} else if (ws[p] == ']') {
							depth--;
						}
						p++;
					}
					ws = ws.substr(0, idx_pos) + var + ws.substr(p);
					search_pos = idx_pos + vlen;
				}
			}
			free(wgsl_str);
			CharString cs = ws.utf8();
			wgsl_str = (char *)malloc(cs.length() + 1);
			memcpy(wgsl_str, cs.get_data(), cs.length() + 1);
		}

		_lower_storage_texture_access(wgsl_str, shader->storage_texture_access, &wgsl_rw_storage_splits, &wgsl_read_storage_to_sampled, &wgsl_storage_tex_format);

		// Reuse the known extent for metadata scans and the WebGPU bridge. With
		// WGPU_STRLEN emdawnwebgpu scans every byte again in JavaScript before
		// decoding these large shader strings.
		const size_t wgsl_length = strlen(wgsl_str);
		const char *wgsl_end = wgsl_str + wgsl_length;

		// Scan WGSL for texture dimension declarations so the BGL uses the right viewDimension.
		// Tint format: "@group(G) @binding(B) var NAME: texture_TYPE<...>;"
		// Also detects sampler / sampler_comparison types.
		{
			for (uint32_t unused_key : _last_unused_binding_keys) {
				wgsl_unused_bindings.insert(unused_key);
			}

			_collect_depth_paired_samplers(wgsl_str, &wgsl_depth_paired_samplers);

			WGPUShaderStage this_stage = WGPUShaderStage_None;
			if (s.shader_stage == RDD::SHADER_STAGE_VERTEX) {
				this_stage = WGPUShaderStage_Vertex;
			} else if (s.shader_stage == RDD::SHADER_STAGE_FRAGMENT) {
				this_stage = WGPUShaderStage_Fragment;
			} else if (s.shader_stage == RDD::SHADER_STAGE_COMPUTE) {
				this_stage = WGPUShaderStage_Compute;
			}

			const char *p = wgsl_str;
			while ((p = _find_before(p, wgsl_end, "@group(")) != nullptr) {
				unsigned int grp = 0, bnd = 0;
				if (parse_group_binding(p, grp, bnd)) {
					// This stage declares this binding, so it is reachable from its
					// entry point; anything Tint pruned is genuinely unused here.
					uint32_t stage_key = ((uint32_t)grp << 16) | (uint32_t)bnd;
					wgsl_binding_stages[stage_key] = (wgsl_binding_stages.has(stage_key) ? wgsl_binding_stages[stage_key] : 0u) | (uint32_t)this_stage;

					// Find the ':' that separates the variable name from the type.
					// This avoids matching "sampler" in variable names like "shadow_sampler".
					const char *colon = strchr(p, ':');
					const char *semi = strchr(p, ';');
					if (!semi) {
						p++;
						continue;
					}
					const char *type_start = colon && colon < semi ? colon + 1 : p;
					const char *limit = semi; // scan up to the semicolon

					const char *fwd = type_start;
					const char *tp = nullptr;
					const char *sp = nullptr; // sampler type position
					while (fwd < limit && *fwd) {
						if (!tp && strncmp(fwd, "texture_", 8) == 0) {
							tp = fwd;
							break;
						}
						if (!sp && strncmp(fwd, "sampler_comparison", 18) == 0) {
							sp = fwd;
							break;
						}
						if (!sp && strncmp(fwd, "sampler", 7) == 0 && fwd[7] != '_') {
							sp = fwd;
							break;
						}
						fwd++;
					}
					// Check for comparison sampler (sampler_comparison type).
					if (sp && strncmp(sp, "sampler_comparison", 18) == 0) {
						uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
						wgsl_is_comparison_sampler[key] = true;
					}
					if (tp) {
						WGPUTextureViewDimension dim = WGPUTextureViewDimension_Undefined;
						// Multisampled variants first (must precede plain texture_2d / texture_depth_2d).
						if (strncmp(tp, "texture_depth_multisampled_2d", 29) == 0) {
							dim = WGPUTextureViewDimension_2D;
							uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
							wgsl_is_multisampled_texture[key] = true;
						} else if (strncmp(tp, "texture_multisampled_2d", 23) == 0) {
							dim = WGPUTextureViewDimension_2D;
							uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
							wgsl_is_multisampled_texture[key] = true;
						} else if (strncmp(tp, "texture_depth_2d_array", 22) == 0) {
							dim = WGPUTextureViewDimension_2DArray;
						} else if (strncmp(tp, "texture_depth_cube_array", 24) == 0) {
							dim = WGPUTextureViewDimension_CubeArray;
						} else if (strncmp(tp, "texture_depth_cube", 18) == 0) {
							dim = WGPUTextureViewDimension_Cube;
						} else if (strncmp(tp, "texture_depth_2d", 16) == 0) {
							dim = WGPUTextureViewDimension_2D;
						} else if (strncmp(tp, "texture_2d_array", 16) == 0) {
							dim = WGPUTextureViewDimension_2DArray;
						} else if (strncmp(tp, "texture_cube_array", 18) == 0) {
							dim = WGPUTextureViewDimension_CubeArray;
						} else if (strncmp(tp, "texture_cube", 12) == 0) {
							dim = WGPUTextureViewDimension_Cube;
						} else if (strncmp(tp, "texture_3d", 10) == 0) {
							dim = WGPUTextureViewDimension_3D;
						} else if (strncmp(tp, "texture_2d", 10) == 0) {
							dim = WGPUTextureViewDimension_2D;
						} else if (strncmp(tp, "texture_1d", 10) == 0) {
							dim = WGPUTextureViewDimension_1D;
						} else if (strncmp(tp, "texture_storage_2d_array", 24) == 0) {
							dim = WGPUTextureViewDimension_2DArray;
						} else if (strncmp(tp, "texture_storage_cube_array", 26) == 0) {
							dim = WGPUTextureViewDimension_CubeArray;
						} else if (strncmp(tp, "texture_storage_2d", 18) == 0) {
							dim = WGPUTextureViewDimension_2D;
						} else if (strncmp(tp, "texture_storage_3d", 18) == 0) {
							dim = WGPUTextureViewDimension_3D;
						}
						if (dim != WGPUTextureViewDimension_Undefined) {
							uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
							if (!wgsl_tex_dims.has(key)) {
								wgsl_tex_dims[key] = dim;
							} else if (wgsl_tex_dims[key] != dim) {
								// Different stages have different types for the same binding — use the later stage value.
								wgsl_tex_dims[key] = dim;
							}
						}
						// Check if this is a depth texture (texture_depth_*).
						if (tp && strncmp(tp, "texture_depth_", 14) == 0) {
							uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
							wgsl_is_depth_texture[key] = true;
						}
						// Record the declared component type for sampled textures.
						// Depth textures have no type parameter and storage textures
						// carry a format instead, so both are skipped here.
						if (strncmp(tp, "texture_depth_", 14) != 0 && strncmp(tp, "texture_storage_", 16) != 0) {
							WGPUTextureSampleType declared = _wgsl_declared_sample_type(tp, limit);
							if (declared != WGPUTextureSampleType_Undefined) {
								uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
								// Later stages win, matching how the dimension above is resolved.
								wgsl_tex_sample_types[key] = declared;
							}
						}
					}
					// Check for depth alias variable: Tint names it "*_depth_alias".
					// The variable name is between "var " and ":".
					{
						const char *var_kw = _find_before(p, semi, "var ");
						if (var_kw) {
							const char *name_start = var_kw + 4;
							// Skip any <...> (e.g., var<uniform>)
							if (*name_start == '<') {
								const char *gt = strchr(name_start, '>');
								if (gt && gt < semi) {
									name_start = gt + 1;
									while (name_start < semi && *name_start == ' ') {
										name_start++;
									}
								}
							}
							int name_len = 0;
							const char *nc = name_start;
							while (nc < semi && *nc != ':' && *nc != ' ') {
								nc++;
								name_len++;
							}
							if (name_len > 12) { // "_depth_alias" is 12 chars
								const char *suffix = name_start + name_len - 12;
								if (strncmp(suffix, "_depth_alias", 12) == 0) {
									uint32_t alias_key = ((uint32_t)grp << 16) | (uint32_t)bnd;
									uint32_t depth_bnd = bnd > 0 ? bnd - 1 : 0;
									wgsl_depth_alias_bindings[alias_key] = depth_bnd;
								}
							}
						}
					}
				}
				p++;
			}
		}

		// Parse storage buffer binding usage metadata from the WGSL translator.
		// Each "//SSBO_USED:group,binding" line at the top of the WGSL indicates
		// a storage buffer that the entry point actually uses (via Tint's call-graph
		// reachability analysis). This lets us set per-stage BGL visibility so
		// fragment-only storage buffers don't consume vertex buffer slots on Metal.
		// Firefox/wgpu enforces Metal's limit of 8 storage buffers per shader stage.
		{
			WGPUShaderStage current_wgpu_stage = WGPUShaderStage_None;
			if (s.shader_stage == RDD::SHADER_STAGE_VERTEX) {
				current_wgpu_stage = WGPUShaderStage_Vertex;
			} else if (s.shader_stage == RDD::SHADER_STAGE_FRAGMENT) {
				current_wgpu_stage = WGPUShaderStage_Fragment;
			} else if (s.shader_stage == RDD::SHADER_STAGE_COMPUTE) {
				current_wgpu_stage = WGPUShaderStage_Compute;
			}

			const char *p = wgsl_str;
			while (strncmp(p, "//SSBO_USED:", 12) == 0) {
				p += 12;
				uint32_t group = 0, binding = 0;
				while (*p >= '0' && *p <= '9') {
					group = group * 10 + (*p - '0');
					p++;
				}
				if (*p == ',') {
					p++;
				}
				while (*p >= '0' && *p <= '9') {
					binding = binding * 10 + (*p - '0');
					p++;
				}
				while (*p == '\n' || *p == '\r') {
					p++;
				}

				uint32_t key = (group << 16) | binding;
				if (wgsl_buffer_stages.has(key)) {
					wgsl_buffer_stages[key] |= (uint32_t)current_wgpu_stage;
				} else {
					wgsl_buffer_stages[key] = (uint32_t)current_wgpu_stage;
				}
			}
		}

		// Scan WGSL for storage buffer access modes and uniform bindings.
		// Tint actual output formats:
		//   - Read-write: "var<storage, read_write>"  (space after comma)
		//   - Read-only:  "var<storage>"              (NO access modifier — Tint omits "read" for LOAD-only)
		{
			const char *p = wgsl_str;
			while ((p = _find_before(p, wgsl_end, "@group(")) != nullptr) {
				unsigned int grp = 0, bnd = 0;
				if (parse_group_binding(p, grp, bnd)) {
					const char *fwd = p;
					const char *limit = fwd + MIN((size_t)(wgsl_end - fwd), (size_t)256);
					while (fwd < limit && *fwd && *fwd != ';') {
						if (strncmp(fwd, "var<storage, read_write>", 24) == 0 ||
								strncmp(fwd, "var<storage,read_write>", 23) == 0) {
							uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
							wgsl_ssbo_readonly[key] = false;
							break;
						} else if (strncmp(fwd, "var<storage, read>", 18) == 0 ||
								strncmp(fwd, "var<storage,read>", 17) == 0) {
							uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
							wgsl_ssbo_readonly[key] = true;
							break;
						} else if (strncmp(fwd, "var<storage>", 12) == 0) {
							uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
							wgsl_ssbo_readonly[key] = true;
							break;
						} else if (strncmp(fwd, "var<uniform", 11) == 0) {
							uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
							wgsl_is_uniform[key] = true;
							break;
						}
						fwd++;
					}
				}
				p++;
			}
		}

		// Scan WGSL for storage texture access mode and format.
		// Tint format: "@group(G) @binding(B) var name: texture_storage_*<format, access>;"
		{
			const char *p = wgsl_str;
			while ((p = _find_before(p, wgsl_end, "@group(")) != nullptr) {
				unsigned int grp = 0, bnd = 0;
				if (parse_group_binding(p, grp, bnd)) {
					const char *fwd = p;
					const char *limit = fwd + MIN((size_t)(wgsl_end - fwd), (size_t)300);
					while (fwd < limit && *fwd && *fwd != ';') {
						if (strncmp(fwd, "texture_storage_", 16) == 0) {
							const char *lt = strchr(fwd, '<');
							if (lt && lt < limit) {
								// Extract format (between < and ,)
								const char *comma = strchr(lt + 1, ',');
								if (comma && comma < limit) {
									uint32_t key = ((uint32_t)grp << 16) | (uint32_t)bnd;
									// Parse format name
									const char *fmt = lt + 1;
									// "limit" bounds the declaration, so an unterminated type list cannot
									// run the name scan off the end of the WGSL buffer.
									WGPUTextureFormat tf = _wgsl_storage_format_from_name(fmt, limit);
									if (tf == WGPUTextureFormat_Undefined) {
										WARN_PRINT(vformat("WebGPU: unrecognized WGSL storage texture format '%s' - the bind group layout cannot match the shader.", String::utf8(fmt, (int)MIN((size_t)32, (size_t)(comma - fmt)))));
										tf = WGPUTextureFormat_RGBA8Unorm;
									}
									wgsl_storage_tex_format[key] = tf;
									// Parse access mode (after comma, skip space)
									const char *acc = comma + 1;
									while (*acc == ' ') {
										acc++;
									}
									WGPUStorageTextureAccess access = WGPUStorageTextureAccess_Undefined;
									if (strncmp(acc, "read_write>", 11) == 0) {
										access = WGPUStorageTextureAccess_ReadWrite;
									} else if (strncmp(acc, "write>", 6) == 0) {
										access = WGPUStorageTextureAccess_WriteOnly;
									} else if (strncmp(acc, "read>", 5) == 0) {
										access = WGPUStorageTextureAccess_ReadOnly;
									}
									if (access != WGPUStorageTextureAccess_Undefined) {
										wgsl_storage_tex_access[key] = access;
									}
								}
							}
							break;
						}
						fwd++;
					}
				}
				p++;
			}
		}

		// Extract per-stage override constant IDs from WGSL (@id(N) override ...).
		// These are present when Tint preserved specialization constants as overrides.
		// Only include overrides whose variable is actually referenced in the shader
		// body (beyond the declaration line). Safari's WebGPU WGSL→MSL compiler
		// crashes when pipeline constants are passed for unreferenced overrides.
		{
			const char *scan = wgsl_str;
			while ((scan = _find_before(scan, wgsl_end, "@id(")) != nullptr) {
				scan += 4; // skip "@id("
				uint32_t oid = 0;
				bool has_digits = false;
				while (*scan >= '0' && *scan <= '9') {
					oid = oid * 10 + (*scan - '0');
					scan++;
					has_digits = true;
				}
				if (has_digits && *scan == ')') {
					detected_override_declarations = true;
					// Extract variable name: skip ") override " then read name up to ":".
					const char *p = scan + 1; // skip ')'
					while (*p == ' ' || *p == '\t' || *p == '\n') {
						p++;
					}
					if (strncmp(p, "override", 8) == 0) {
						p += 8;
						while (*p == ' ' || *p == '\t') {
							p++;
						}
						const char *name_start = p;
						while (*p != ':' && *p != '\0' && *p != ' ' && *p != '\n') {
							p++;
						}
						int name_len = (int)(p - name_start);
						if (name_len > 0 && name_len < 256) {
							// Copy the variable name to a null-terminated buffer for strstr.
							char name_buf[256];
							memcpy(name_buf, name_start, name_len);
							name_buf[name_len] = '\0';
							// Check if this variable name is referenced beyond its declaration.
							// Search from after the declaration line (past the ';').
							const char *decl_end = p;
							while (*decl_end && *decl_end != '\n') {
								decl_end++;
							}
							bool found_usage = false;
							const char *search = decl_end;
							while ((search = _find_before(search, wgsl_end, name_buf)) != nullptr) {
								// Verify it's a whole-word match (not a substring of another identifier).
								if (search + name_len <= wgsl_end) {
									char before = (search > wgsl_str) ? *(search - 1) : ' ';
									char after = *(search + name_len);
									bool boundary_before = !(before >= 'a' && before <= 'z') && !(before >= 'A' && before <= 'Z') && !(before >= '0' && before <= '9') && before != '_';
									bool boundary_after = !(after >= 'a' && after <= 'z') && !(after >= 'A' && after <= 'Z') && !(after >= '0' && after <= '9') && after != '_';
									if (boundary_before && boundary_after) {
										found_usage = true;
										break;
									}
								}
								search++;
							}
							if (found_usage) {
								shader->stage_override_ids[s.shader_stage].insert(oid);
							}
						} else {
							// Fallback: couldn't parse name, include the override to be safe.
							shader->stage_override_ids[s.shader_stage].insert(oid);
						}
					} else {
						// Not followed by "override" keyword — include to be safe.
						shader->stage_override_ids[s.shader_stage].insert(oid);
					}
				}
			}
		}

		if (s.shader_stage < 6) {
			// Share the translation cache's UTF-8 storage when device-specific
			// rewrites left it unchanged. Otherwise retain the rewritten source.
			MutexLock lock(_wgsl_cache_mutex);
			const CharString *cached = _spv_to_wgsl_cache.getptr(spv_hash);
			if (cached && (size_t)cached->length() == wgsl_length && memcmp(cached->get_data(), wgsl_str, wgsl_length) == 0) {
				shader->stage_wgsl[s.shader_stage] = *cached;
			} else {
				shader->stage_wgsl[s.shader_stage] = CharString(wgsl_str);
			}
		}
		free(wgsl_str);
	}

	// Snapshot refresh is implemented at compute dispatch boundaries. Giving a
	// graphics stage access to a split image would otherwise validate while
	// reading an uninitialized shadow. Reject only reachable graphics splits;
	// native read/write formats and readonly sampled conversions remain valid.
	for (const KeyValue<uint32_t, uint32_t> &split : wgsl_rw_storage_splits) {
		const uint32_t godot_key = (split.key & 0xffff0000) | ((split.key & 0xffff) / 2);
		const uint32_t *stages = godot_binding_stages.getptr(godot_key);
		if (stages && (*stages & (WGPUShaderStage_Vertex | WGPUShaderStage_Fragment))) {
			error_text = vformat("WebGPU: split read/write storage textures require a compute stage (shader '%s', set %d binding %d).", shader->name, godot_key >> 16, godot_key & 0xffff);
			break;
		}
	}

	shader->has_override_declarations = detected_override_declarations;

	if (detected_override_declarations) {
		print_verbose(vformat("WebGPU: shader '%s' has override declarations — will use pipeline constants for specialization.", shader->name));
	}

	if (!error_text.is_empty()) {
		goto cleanup;
	}

	{ // Block scope: variables here (LocalVector, String) have non-trivial
	  // destructors and must not be jumped over by goto.

		// --- Build WGPUBindGroupLayout for each descriptor set ---
		const uint32_t set_count = (uint32_t)shader_refl.uniform_sets.size();
		shader->bind_group_infos.resize(set_count);
		shader->bind_group_layouts.resize(set_count);

		for (uint32_t set = 0; set < set_count; set++) {
			const Vector<RenderingDeviceCommons::ShaderUniform> &set_uniforms = shader_refl.uniform_sets[set];

			// Count entries — combined sampler+texture expands to 2 entries each.
			uint32_t entry_count = 0;
			for (int i = 0; i < set_uniforms.size(); i++) {
				if (set_uniforms[i].type == RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE) {
					entry_count += 2; // Sampler + texture.
				} else {
					entry_count += 1;
				}
			}

			LocalVector<WGPUBindGroupLayoutEntry> entries;
			entries.resize(entry_count);

			WGShader::BindGroupInfo &bgi = shader->bind_group_infos[set];
			bgi.entries.resize(set_uniforms.size());

			uint32_t e_idx = 0;
			for (int u_idx = 0; u_idx < set_uniforms.size(); u_idx++) {
				const RenderingDeviceCommons::ShaderUniform &u = set_uniforms[u_idx];
				WGShader::BindGroupEntry &bge = bgi.entries[u_idx];
				// Reflection says which stages *mention* a uniform; the WGSL says which
				// stages can actually reach it. Prefer the latter: WebGPU enforces
				// per-stage resource limits (16 samplers), and marking every binding
				// visible to both stages busts them on Godot's scene shader. Falls back
				// to reflection for anything not seen in the WGSL (e.g. bindings the
				// driver injects itself).
				auto vis_for = [&](uint32_t p_wgsl_binding) -> WGPUShaderStage {
					// The SPIR-V analysis is in Godot's binding numbers; the WGSL ones
					// are doubled by split_combined_samplers.
					uint32_t godot_key = ((uint32_t)set << 16) | (p_wgsl_binding / 2);
					if (any_stage_analyzed) {
						const uint32_t *mask = godot_binding_stages.getptr(godot_key);
						// Absent means no stage of any specialization mentions it, so it
						// needs a layout entry but no visibility - which is what keeps
						// the aliased samplers off the per-stage budget.
						return mask ? (WGPUShaderStage)*mask : WGPUShaderStage_None;
					}

					uint32_t key = ((uint32_t)set << 16) | p_wgsl_binding;
					if (wgsl_binding_stages.has(key)) {
						return (WGPUShaderStage)wgsl_binding_stages[key];
					}
					if (wgsl_unused_bindings.has(key)) {
						// Preprocessing aliased this one away, so no stage can reach it.
						return WGPUShaderStage_None;
					}
					// Absent from every stage's WGSL. That usually means unused, but a
					// specialized module built later can declare bindings the base module
					// did not, so hiding it is only safe where it buys something: WebGPU's
					// tight per-stage budgets are samplers (16) and storage buffers (10),
					// both of which Godot's scene shader busts. Textures and uniform
					// buffers have room to spare (48 and 12), so those keep reflection's
					// answer and stay compatible with specialized modules.
					const bool tight_budget = u.type == RDD::UNIFORM_TYPE_SAMPLER ||
							u.type == RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE ||
							u.type == RDD::UNIFORM_TYPE_STORAGE_BUFFER;
					if (tight_budget) {
						return WGPUShaderStage_None;
					}
					return _stages_to_wgpu_visibility((uint32_t)u.stages);
				};
				// Prefer the SPIR-V image type over what the translated module declared:
				// a binding the base module pruned has no declaration to read, and
				// guessing 2D is how a 3D colour-correction LUT ended up rejected.
				auto spirv_dim_for = [&](WGPUTextureViewDimension p_fallback, bool *r_multisampled) -> WGPUTextureViewDimension {
					const spirv_preprocess::ImageBindingInfo *info =
							godot_binding_images.getptr(((uint32_t)set << 16) | u.binding);
					if (!info) {
						return p_fallback;
					}
					if (r_multisampled && info->multisampled) {
						*r_multisampled = true;
					}
					switch (info->dim) {
						case 0:
							return WGPUTextureViewDimension_1D;
						case 1:
							return info->arrayed ? WGPUTextureViewDimension_2DArray : WGPUTextureViewDimension_2D;
						case 2:
							return WGPUTextureViewDimension_3D;
						case 3:
							return info->arrayed ? WGPUTextureViewDimension_CubeArray : WGPUTextureViewDimension_Cube;
						default:
							return p_fallback;
					}
				};

				auto storage_format_for = [&](uint32_t p_key) -> WGPUTextureFormat {
					if (const WGPUTextureFormat *format = wgsl_storage_tex_format.getptr(p_key)) {
						return *format;
					}
					const uint32_t key = ((uint32_t)set << 16) | u.binding;
					const spirv_preprocess::ImageBindingInfo *info = godot_binding_images.getptr(key);
					if ((!info || info->format == 0) && !source_image_formats_loaded) {
						// Cached analysis v1 omits the image format. Recover it only
						// for a storage declaration Tint removed.
						for (const Vector<uint8_t> &raw : shader->stage_spirv) {
							spirv_preprocess::binding_image_info(raw, &godot_binding_images);
						}
						source_image_formats_loaded = true;
						info = godot_binding_images.getptr(key);
					}
					return info ? _promote_storage_format(_spirv_storage_format(info->format)) : WGPUTextureFormat_Undefined;
				};

				auto sampled_type_for = [&](uint32_t p_key, bool p_depth, bool p_multisampled) -> WGPUTextureSampleType {
					if (!wgsl_tex_sample_types.has(p_key)) {
						const uint32_t key = ((uint32_t)set << 16) | u.binding;
						const spirv_preprocess::ImageBindingInfo *info = godot_binding_images.getptr(key);
						if ((!info || info->sampled_type == UINT32_MAX) && !source_image_formats_loaded) {
							// A pruned texture has no WGSL type. Cached analysis v1
							// omits its scalar type, so recover that contract from source.
							for (const Vector<uint8_t> &raw : shader->stage_spirv) {
								spirv_preprocess::binding_image_info(raw, &godot_binding_images);
							}
							source_image_formats_loaded = true;
							info = godot_binding_images.getptr(key);
						}
						if (info) {
							if (info->sampled_type == 1) {
								return WGPUTextureSampleType_Sint;
							}
							if (info->sampled_type == 2) {
								return WGPUTextureSampleType_Uint;
							}
							p_depth |= info->depth == 1;
						}
					}
					const uint32_t source_key = ((uint32_t)set << 16) | u.binding;
					const bool filtering = !sampled_usage_analyzed.has(source_key) || sampled_usage_filtering.has(source_key);
					return _resolve_texture_sample_type(wgsl_tex_sample_types, p_key, p_depth, p_multisampled, filtering);
				};

				WGPUShaderStage vis = vis_for(u.binding * 2);

				bge.godot_type = u.type;

				switch (u.type) {
					case RDD::UNIFORM_TYPE_SAMPLER: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						// FLATTEN-BA pass removes all binding_array<T,N> from WGSL,
						// so layout entries are always non-array (no bindingArraySize).
						{
							uint32_t k = ((uint32_t)set << 16) | (u.binding * 2);
							entry.sampler.type = (wgsl_is_comparison_sampler.has(k) && wgsl_is_comparison_sampler[k])
									? WGPUSamplerBindingType_Comparison
									: (wgsl_depth_paired_samplers.has(k) ? WGPUSamplerBindingType_NonFiltering
																		 : WGPUSamplerBindingType_Filtering);
						}
						bge.layout_entry = entry;
						bge.array_length = 1;
					} break;

					case RDD::UNIFORM_TYPE_TEXTURE:
					case RDD::UNIFORM_TYPE_INPUT_ATTACHMENT: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						// FLATTEN-BA pass removes all binding_array<T,N> from WGSL,
						// so layout entries are always non-array (no bindingArraySize).
						{
							uint32_t k = ((uint32_t)set << 16) | (u.binding * 2);
							bool is_ms = wgsl_is_multisampled_texture.has(k) && wgsl_is_multisampled_texture[k];
							bool is_depth = wgsl_is_depth_texture.has(k) && wgsl_is_depth_texture[k];
							// Resolve the dimension first: it can also discover that the
							// texture is multisampled, which changes the sample type below.
							entry.texture.viewDimension = spirv_dim_for(
									wgsl_tex_dims.has(k) ? wgsl_tex_dims[k] : WGPUTextureViewDimension_2D, &is_ms);
							entry.texture.sampleType = sampled_type_for(k, is_depth, is_ms);
							entry.texture.multisampled = is_ms;
						}
						bge.layout_entry = entry;
						bge.array_length = 1;
					} break;

					case RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE: {
						// Combined sampler+texture split by our SPIR-V preprocessor:
						// Sampler at binding*2+0, texture at binding*2+1 in the modified SPIR-V → matches Tint WGSL output.
						//
						// Exception: a multisampled combined sampler has no sampler in WGSL at
						// all. MSAA textures can only be textureLoad'ed, so the preprocessor
						// emits a single bare texture at the sampler's own slot. Declaring a
						// sampler there regardless makes the layout contradict the shader
						// ("Binding type in the shader (texture) doesn't match the type in the
						// layout (sampler)") and every pipeline using the set is born invalid.
						{
							const uint32_t samp_k = ((uint32_t)set << 16) | (u.binding * 2 + 0);
							if (wgsl_tex_dims.has(samp_k) || wgsl_is_multisampled_texture.has(samp_k)) {
								WGPUBindGroupLayoutEntry &only_entry = entries[e_idx++];
								only_entry = {};
								only_entry.binding = u.binding * 2 + 0;
								only_entry.visibility = vis_for(u.binding * 2 + 0);
								bool is_ms = wgsl_is_multisampled_texture.has(samp_k) && wgsl_is_multisampled_texture[samp_k];
								const bool is_depth = wgsl_is_depth_texture.has(samp_k) && wgsl_is_depth_texture[samp_k];
								only_entry.texture.viewDimension = spirv_dim_for(
										wgsl_tex_dims.has(samp_k) ? wgsl_tex_dims[samp_k] : WGPUTextureViewDimension_2D, &is_ms);
								only_entry.texture.sampleType = sampled_type_for(samp_k, is_depth, is_ms);
								only_entry.texture.multisampled = is_ms;
								bge.layout_entry = only_entry;
								bge.combined_collapsed_to_texture = true;
								bge.array_length = 1;
								break;
							}
						}

						WGPUBindGroupLayoutEntry &samp_entry = entries[e_idx++];
						samp_entry = {};
						samp_entry.binding = u.binding * 2 + 0;
						samp_entry.visibility = vis_for(u.binding * 2 + 0);
						{
							uint32_t k = ((uint32_t)set << 16) | (u.binding * 2 + 0);
							samp_entry.sampler.type = (wgsl_is_comparison_sampler.has(k) && wgsl_is_comparison_sampler[k])
									? WGPUSamplerBindingType_Comparison
									: (wgsl_depth_paired_samplers.has(k) ? WGPUSamplerBindingType_NonFiltering
																		 : WGPUSamplerBindingType_Filtering);
						}

						WGPUBindGroupLayoutEntry &tex_entry = entries[e_idx++];
						tex_entry = {};
						tex_entry.binding = u.binding * 2 + 1;
						tex_entry.visibility = vis_for(u.binding * 2 + 1);
						{
							uint32_t k = ((uint32_t)set << 16) | (u.binding * 2 + 1);
							bool is_ms = wgsl_is_multisampled_texture.has(k) && wgsl_is_multisampled_texture[k];
							bool is_depth = wgsl_is_depth_texture.has(k) && wgsl_is_depth_texture[k];
							// Dimension first: it can also reveal a multisampled texture,
							// which changes the sample type below.
							tex_entry.texture.viewDimension = spirv_dim_for(
									wgsl_tex_dims.has(k) ? wgsl_tex_dims[k] : WGPUTextureViewDimension_2D, &is_ms);
							tex_entry.texture.sampleType = sampled_type_for(k, is_depth, is_ms);
							tex_entry.texture.multisampled = is_ms;
							// Keep the unused sampler half compatible with an exact-fetch
							// texture contract, including a Godot-provided linear sampler.
							if (tex_entry.texture.sampleType == WGPUTextureSampleType_UnfilterableFloat) {
								samp_entry.sampler.type = WGPUSamplerBindingType_NonFiltering;
							}
						}

						bge.layout_entry = tex_entry; // Store texture entry as the primary.
						// Keep the sampler half's declared type: it is not recoverable from
						// layout_entry, and uniform_set_create needs it to pick a compatible sampler.
						bge.combined_sampler_type = samp_entry.sampler.type;
					} break;

					case RDD::UNIFORM_TYPE_IMAGE: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						uint32_t k = ((uint32_t)set << 16) | (u.binding * 2);
						if (wgsl_read_storage_to_sampled.has(k)) {
							// Read-only storage texture was converted to sampled texture_2d.
							// Create a sampled texture BGL entry instead of storage.
							WGPUTextureFormat fmt = storage_format_for(k);
							if (fmt == WGPUTextureFormat_Undefined) {
								error_text = vformat("WebGPU: missing storage format for set %d binding %d in %s.", set, u.binding, shader->name);
								goto cleanup;
							}
							entry.texture.sampleType = _resolve_storage_sampled_type(wgsl_tex_sample_types, k, fmt);
							entry.texture.viewDimension = spirv_dim_for(
									wgsl_tex_dims.has(k) ? wgsl_tex_dims[k] : WGPUTextureViewDimension_2D, nullptr);
							entry.texture.multisampled = false;
						} else {
							WGPUTextureFormat fmt = storage_format_for(k);
							if (fmt == WGPUTextureFormat_Undefined) {
								error_text = vformat("WebGPU: missing storage format for set %d binding %d in %s.", set, u.binding, shader->name);
								goto cleanup;
							}
							WGPUStorageTextureAccess access = wgsl_storage_tex_access.has(k)
									? wgsl_storage_tex_access[k]
									: (u.writable || vis == WGPUShaderStage_None ? WGPUStorageTextureAccess_WriteOnly : WGPUStorageTextureAccess_ReadOnly);
							entry.storageTexture.access = access;
							entry.storageTexture.format = fmt;
							entry.storageTexture.viewDimension = spirv_dim_for(
									wgsl_tex_dims.has(k) ? wgsl_tex_dims[k] : WGPUTextureViewDimension_2D, nullptr);
						}
						bge.layout_entry = entry;
					} break;

					case RDD::UNIFORM_TYPE_UNIFORM_BUFFER: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						entry.buffer.type = WGPUBufferBindingType_Uniform;
						entry.buffer.hasDynamicOffset = false;
						entry.buffer.minBindingSize = 0;
						bge.layout_entry = entry;
					} break;

					case RDD::UNIFORM_TYPE_STORAGE_BUFFER: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						uint32_t k = ((uint32_t)set << 16) | (u.binding * 2);
						// Check if WGSL scan shows this is actually a storage texture.
						if (wgsl_storage_tex_format.has(k)) {
							WGPUTextureFormat fmt = wgsl_storage_tex_format[k];
							WGPUStorageTextureAccess access = wgsl_storage_tex_access.has(k)
									? wgsl_storage_tex_access[k]
									: (u.writable ? WGPUStorageTextureAccess_WriteOnly : WGPUStorageTextureAccess_ReadOnly);
							entry.storageTexture.access = access;
							entry.storageTexture.format = fmt;
							entry.storageTexture.viewDimension = wgsl_tex_dims.has(k) ? wgsl_tex_dims[k] : WGPUTextureViewDimension_2D;

						} else if (wgsl_is_uniform.has(k) && wgsl_is_uniform[k]) {
							// Tint emitted var<uniform> for this binding.
							entry.buffer.type = WGPUBufferBindingType_Uniform;
						} else {
							bool is_readonly = wgsl_ssbo_readonly.has(k) ? wgsl_ssbo_readonly[k] : !u.writable;
							entry.buffer.type = is_readonly ? WGPUBufferBindingType_ReadOnlyStorage : WGPUBufferBindingType_Storage;
							// Use per-stage visibility from Tint metadata for storage buffers.
							// Firefox/wgpu enforces Metal's limit of 8 storage buffers per shader stage.
							if (wgsl_buffer_stages.has(k)) {
								entry.visibility = (WGPUShaderStage)wgsl_buffer_stages[k];
							} else if (!wgsl_buffer_stages.is_empty()) {
								// Buffer is declared in SPIR-V but not used by any entry point.
								// Set visibility to None — doesn't count against any stage's limit.
								entry.visibility = (WGPUShaderStage)0;
							}
						}
						bge.layout_entry = entry;
					} break;

					// Task 7.5: Dynamic variants — hasDynamicOffset=true allows the
					// bind group to be set with per-frame offsets via wgpuRenderPassEncoderSetBindGroup.
					case RDD::UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						entry.buffer.type = WGPUBufferBindingType_Uniform;
						entry.buffer.hasDynamicOffset = true;
						entry.buffer.minBindingSize = 0;
						bge.layout_entry = entry;
					} break;

					case RDD::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						bool is_storage_tex = false;
						{
							uint32_t k = ((uint32_t)set << 16) | (u.binding * 2);
							if (wgsl_storage_tex_format.has(k)) {
								is_storage_tex = true;
								WGPUTextureFormat fmt = wgsl_storage_tex_format[k];
								WGPUStorageTextureAccess access = wgsl_storage_tex_access.has(k)
										? wgsl_storage_tex_access[k]
										: (u.writable ? WGPUStorageTextureAccess_WriteOnly : WGPUStorageTextureAccess_ReadOnly);
								entry.storageTexture.access = access;
								entry.storageTexture.format = fmt;
								entry.storageTexture.viewDimension = wgsl_tex_dims.has(k) ? wgsl_tex_dims[k] : WGPUTextureViewDimension_2D;
							} else if (wgsl_is_uniform.has(k) && wgsl_is_uniform[k]) {
								entry.buffer.type = WGPUBufferBindingType_Uniform;
							} else {
								bool is_readonly = wgsl_ssbo_readonly.has(k) ? wgsl_ssbo_readonly[k] : !u.writable;
								entry.buffer.type = is_readonly ? WGPUBufferBindingType_ReadOnlyStorage : WGPUBufferBindingType_Storage;
								// Use per-stage visibility from Tint metadata (see UNIFORM_TYPE_STORAGE_BUFFER above).
								if (wgsl_buffer_stages.has(k)) {
									entry.visibility = (WGPUShaderStage)wgsl_buffer_stages[k];
								} else if (!wgsl_buffer_stages.is_empty()) {
									entry.visibility = (WGPUShaderStage)0;
								}
							}
						}
						// Only buffer bindings support dynamic offsets; storage textures must not set it.
						entry.buffer.hasDynamicOffset = !is_storage_tex;
						entry.buffer.minBindingSize = 0;
						bge.layout_entry = entry;
					} break;

					// WebGPU has no texel buffers (TBOs); emulate as uniform or storage buffers based on WGSL.
					case RDD::UNIFORM_TYPE_TEXTURE_BUFFER:
					case RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						// Tint may convert TBOs to var<uniform> or var<storage,read> depending on usage.
						{
							uint32_t k = ((uint32_t)set << 16) | (u.binding * 2);
							if (wgsl_is_uniform.has(k) && wgsl_is_uniform[k]) {
								entry.buffer.type = WGPUBufferBindingType_Uniform;
							} else if (wgsl_ssbo_readonly.has(k)) {
								entry.buffer.type = wgsl_ssbo_readonly[k] ? WGPUBufferBindingType_ReadOnlyStorage : WGPUBufferBindingType_Storage;
							} else {
								entry.buffer.type = WGPUBufferBindingType_ReadOnlyStorage; // default fallback
							}
						}
						entry.buffer.hasDynamicOffset = false;
						entry.buffer.minBindingSize = 0;
						bge.layout_entry = entry;
					} break;

					case RDD::UNIFORM_TYPE_IMAGE_BUFFER: {
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						uint32_t k = ((uint32_t)set << 16) | (u.binding * 2);
						// Tint may convert image buffers to texture_storage_*.
						if (wgsl_storage_tex_format.has(k)) {
							WGPUTextureFormat fmt = wgsl_storage_tex_format[k];
							WGPUStorageTextureAccess access = wgsl_storage_tex_access.has(k)
									? wgsl_storage_tex_access[k]
									: (u.writable ? WGPUStorageTextureAccess_WriteOnly : WGPUStorageTextureAccess_ReadOnly);
							entry.storageTexture.access = access;
							entry.storageTexture.format = fmt;
							entry.storageTexture.viewDimension = wgsl_tex_dims.has(k) ? wgsl_tex_dims[k] : WGPUTextureViewDimension_2D;
						} else {
							entry.buffer.type = WGPUBufferBindingType_Storage;
							entry.buffer.hasDynamicOffset = false;
							entry.buffer.minBindingSize = 0;
						}
						bge.layout_entry = entry;
					} break;

					default:
						WARN_PRINT_ONCE(vformat("WebGPU: unhandled uniform type %d in bind group layout.", (int)u.type));
						WGPUBindGroupLayoutEntry &entry = entries[e_idx++];
						entry = {};
						entry.binding = u.binding * 2; // Preprocessing doubles all non-combined bindings.
						entry.visibility = vis;
						entry.buffer.type = WGPUBufferBindingType_Uniform;
						bge.layout_entry = entry;
						break;
				}
			}

			// entry_count assumed two entries for every combined sampler+texture. Any that
			// collapsed to a lone texture used one, so drop the unwritten tail before the
			// extra entries below are appended — a zeroed leftover would be an entry at
			// binding 0 with no resource type at all.
			entries.resize(e_idx);

			// Add BGL entries for depth alias variables.
			// Tint splits mixed-usage depth textures: original→Depth at binding B,
			// clone→Float at binding B+1 (named "*_depth_alias").
			for (const KeyValue<uint32_t, uint32_t> &kv : wgsl_depth_alias_bindings) {
				uint32_t alias_key = kv.key;
				uint32_t alias_grp = alias_key >> 16;
				uint32_t alias_bnd = alias_key & 0xFFFF;
				if (alias_grp != set) {
					continue;
				}
				WGPUBindGroupLayoutEntry alias_entry = {};
				alias_entry.binding = alias_bnd;
				alias_entry.visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment;
				alias_entry.texture.sampleType = WGPUTextureSampleType_Float;
				alias_entry.texture.viewDimension = wgsl_tex_dims.has(alias_key) ? wgsl_tex_dims[alias_key] : WGPUTextureViewDimension_2D;
				alias_entry.texture.multisampled = false;
				entries.push_back(alias_entry);
			}

			// Add BGL entries for read_write storage texture shadow read bindings.
			// Each shadow is a sampled texture at (write_binding + 1), NOT a ReadOnly
			// storage texture, because ReadOnly access requires the
			// readonly-and-readwrite-storage-textures feature which Firefox lacks.
			for (const KeyValue<uint32_t, uint32_t> &kv : wgsl_rw_storage_splits) {
				uint32_t write_key = kv.key;
				uint32_t shadow_bnd = kv.value;
				uint32_t split_grp = write_key >> 16;
				if (split_grp != set) {
					continue;
				}
				uint32_t shadow_key = ((uint32_t)split_grp << 16) | shadow_bnd;
				WGPUTextureFormat shadow_fmt = wgsl_storage_tex_format.has(shadow_key) ? wgsl_storage_tex_format[shadow_key] : WGPUTextureFormat_RGBA8Unorm;
				WGPUBindGroupLayoutEntry shadow_entry = {};
				shadow_entry.binding = shadow_bnd;
				const uint32_t godot_key = (write_key & 0xffff0000) | ((write_key & 0xffff) / 2);
				shadow_entry.visibility = godot_binding_stages.has(godot_key) ? (WGPUShaderStage)godot_binding_stages[godot_key] : WGPUShaderStage_Compute;
				shadow_entry.texture.sampleType = _resolve_storage_sampled_type(wgsl_tex_sample_types, shadow_key, shadow_fmt);
				shadow_entry.texture.viewDimension = wgsl_tex_dims.has(shadow_key) ? wgsl_tex_dims[shadow_key] : WGPUTextureViewDimension_2D;
				shadow_entry.texture.multisampled = false;
				entries.push_back(shadow_entry);
			}

			// Log any duplicate binding indices for debugging.
			for (uint32_t a = 0; a < entries.size(); a++) {
				for (uint32_t b = a + 1; b < entries.size(); b++) {
					if (entries[a].binding == entries[b].binding) {
						WEBGPU_DIAG({ console.error('[BGL-DUP] set=' + $0 + ' binding=' + $1 + ' idx_a=' + $2 + ' idx_b=' + $3); }, (int)set, (int)entries[a].binding, (int)a, (int)b);
					}
				}
			}

			WGPUBindGroupLayoutDescriptor layout_desc = {};
			layout_desc.entryCount = entries.size();
			layout_desc.entries = entries.size() > 0 ? entries.ptr() : nullptr;

			// Label the BGL so JS-side patch logs identify it.
			String _bgl_label = "bgl:" + shader->name + ":set" + itos((int)set);
			CharString _bgl_label_cs = _bgl_label.utf8();
			layout_desc.label = { _bgl_label_cs.get_data(), WGPU_STRLEN };

			shader->bind_group_layouts[set] = wgpuDeviceCreateBindGroupLayout(device, &layout_desc);
			if (shader->bind_group_layouts[set] == nullptr) {
				error_text = "WebGPU: wgpuDeviceCreateBindGroupLayout failed.";
				goto cleanup;
			}
		}

		// Store depth alias bindings on the shader for use during uniform_set_create.
		shader->depth_alias_bindings = wgsl_depth_alias_bindings;

		// Store read_write storage texture splits for bind group creation.
		shader->rw_storage_splits = wgsl_rw_storage_splits;
		shader->read_storage_to_sampled = wgsl_read_storage_to_sampled;

		// --- Build WGPUPipelineLayout ---
		// The number of bind groups in the pipeline layout must cover:
		//   - All descriptor sets (0 .. set_count - 1)
		//   - The push constant bind group slot (if any)
		const bool has_pc = wg_container->has_push_constants();
		const uint32_t pc_group = has_pc ? wg_container->get_push_constant_bind_group() : UINT32_MAX;
		const uint32_t total_groups = has_pc ? MAX(set_count, pc_group + 1) : set_count;

		LocalVector<WGPUBindGroupLayout> all_layouts;
		all_layouts.resize(total_groups);

		// Use the persistent empty layout for gap slots between sets and push constant slot.

		for (uint32_t i = 0; i < total_groups; i++) {
			if (has_pc && i == pc_group) {
				// Build a merged layout: the shader's own group entries (material uniforms,
				// textures, etc.) PLUS the PC ring-buffer entry at binding 0 with hasDynamicOffset.
				// This is needed because calling setBindGroup() twice for the same group index
				// overrides the first binding — we must combine both into one layout/bind group.
				bool has_existing = (i < set_count && i < (uint32_t)shader->bind_group_infos.size() &&
						!shader->bind_group_infos[i].entries.is_empty());
				if (has_existing) {
					// Rebuild all layout entries for this group (both sampler AND texture for
					// combined types — bge.layout_entry only stores the texture entry).
					LocalVector<WGPUBindGroupLayoutEntry> merged_entries;
					const Vector<RenderingDeviceCommons::ShaderUniform> &pc_uniforms = shader_refl.uniform_sets[i];
					for (int u_idx2 = 0; u_idx2 < pc_uniforms.size(); u_idx2++) {
						const RenderingDeviceCommons::ShaderUniform &pu = pc_uniforms[u_idx2];
						WGPUShaderStage pvis = _stages_to_wgpu_visibility((uint32_t)pu.stages);
						// A collapsed pair is already a single complete entry — rebuilding it
						// as sampler+texture here would reintroduce the layout/shader conflict.
						if (pu.type == RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE &&
								shader->bind_group_infos[i].entries[u_idx2].combined_collapsed_to_texture) {
							merged_entries.push_back(shader->bind_group_infos[i].entries[u_idx2].layout_entry);
						} else if (pu.type == RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE) {
							WGPUBindGroupLayoutEntry se = {}, te = {};
							se.binding = pu.binding * 2 + 0;
							se.visibility = pvis;
							// Must agree with the per-set BGL above, including the depth-paired
							// case: uniform_set_create picks the sampler from that layout, and a
							// disagreement here fails bind group creation against this one.
							{
								uint32_t k = ((uint32_t)i << 16) | (pu.binding * 2 + 0);
								se.sampler.type = (wgsl_is_comparison_sampler.has(k) && wgsl_is_comparison_sampler[k])
										? WGPUSamplerBindingType_Comparison
										: (wgsl_depth_paired_samplers.has(k) ? WGPUSamplerBindingType_NonFiltering
																			 : WGPUSamplerBindingType_Filtering);
							}
							te.binding = pu.binding * 2 + 1;
							te.visibility = pvis;
							{
								uint32_t k = ((uint32_t)i << 16) | (pu.binding * 2 + 1);
								bool is_ms = wgsl_is_multisampled_texture.has(k) && wgsl_is_multisampled_texture[k];
								bool is_depth = wgsl_is_depth_texture.has(k) && wgsl_is_depth_texture[k];
								const uint32_t source_key = ((uint32_t)i << 16) | pu.binding;
								const bool filtering = !sampled_usage_analyzed.has(source_key) || sampled_usage_filtering.has(source_key);
								te.texture.sampleType = _resolve_texture_sample_type(wgsl_tex_sample_types, k, is_depth, is_ms, filtering);
								te.texture.viewDimension = wgsl_tex_dims.has(k) ? wgsl_tex_dims[k] : WGPUTextureViewDimension_2D;
								te.texture.multisampled = is_ms;
								if (te.texture.sampleType == WGPUTextureSampleType_UnfilterableFloat) {
									se.sampler.type = WGPUSamplerBindingType_NonFiltering;
								}
							}
							merged_entries.push_back(se);
							merged_entries.push_back(te);
						} else {
							// For all other types, just copy the existing bge.layout_entry.
							merged_entries.push_back(shader->bind_group_infos[i].entries[u_idx2].layout_entry);
						}
					}
					// Add the PC ring-buffer entry: PUSH_CONSTANT_RING_BINDING, uniform, hasDynamicOffset=true.
					// Safety: skip if any existing entry is already at PUSH_CONSTANT_RING_BINDING.
					bool has_pc_binding = false;
					for (const auto &me : merged_entries) {
						if (me.binding == PUSH_CONSTANT_RING_BINDING) {
							has_pc_binding = true;
							break;
						}
					}
					WGPUBindGroupLayoutEntry pc_entry = {};
					pc_entry.binding = PUSH_CONSTANT_RING_BINDING;
					pc_entry.visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment | WGPUShaderStage_Compute;
					pc_entry.buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
					pc_entry.buffer.hasDynamicOffset = true;
					pc_entry.buffer.minBindingSize = 0;
					if (!has_pc_binding) {
						merged_entries.push_back(pc_entry);
					}

					// Add depth alias entries to the merged layout.
					for (const KeyValue<uint32_t, uint32_t> &kv : wgsl_depth_alias_bindings) {
						uint32_t alias_grp = kv.key >> 16;
						uint32_t alias_bnd = kv.key & 0xFFFF;
						if (alias_grp != i) {
							continue;
						}
						WGPUBindGroupLayoutEntry ae = {};
						ae.binding = alias_bnd;
						ae.visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment;
						ae.texture.sampleType = WGPUTextureSampleType_Float;
						ae.texture.viewDimension = wgsl_tex_dims.has(kv.key) ? wgsl_tex_dims[kv.key] : WGPUTextureViewDimension_2D;
						ae.texture.multisampled = false;
						merged_entries.push_back(ae);
					}
					// Add rw_storage split entries to the merged layout (sampled texture, not ReadOnly storage).
					for (const KeyValue<uint32_t, uint32_t> &kv : wgsl_rw_storage_splits) {
						uint32_t split_grp = kv.key >> 16;
						uint32_t shadow_bnd = kv.value;
						if (split_grp != i) {
							continue;
						}
						uint32_t shadow_key = ((uint32_t)split_grp << 16) | shadow_bnd;
						WGPUTextureFormat shadow_fmt = wgsl_storage_tex_format.has(shadow_key) ? wgsl_storage_tex_format[shadow_key] : WGPUTextureFormat_RGBA8Unorm;
						WGPUBindGroupLayoutEntry se = {};
						se.binding = shadow_bnd;
						const uint32_t godot_key = (kv.key & 0xffff0000) | ((kv.key & 0xffff) / 2);
						se.visibility = godot_binding_stages.has(godot_key) ? (WGPUShaderStage)godot_binding_stages[godot_key] : WGPUShaderStage_Compute;
						se.texture.sampleType = _resolve_storage_sampled_type(wgsl_tex_sample_types, shadow_key, shadow_fmt);
						se.texture.viewDimension = wgsl_tex_dims.has(shadow_key) ? wgsl_tex_dims[shadow_key] : WGPUTextureViewDimension_2D;
						se.texture.multisampled = false;
						merged_entries.push_back(se);
					}

					WGPUBindGroupLayoutDescriptor merged_desc = {};
					merged_desc.entryCount = merged_entries.size();
					merged_desc.entries = merged_entries.ptr();
					shader->merged_pc_group_layout = wgpuDeviceCreateBindGroupLayout(device, &merged_desc);
					if (!shader->merged_pc_group_layout) {
						error_text = "WebGPU: failed to create merged PC+material bind group layout.";
						goto cleanup;
					}
					all_layouts[i] = shader->merged_pc_group_layout;
				} else {
					// No material uniforms at this group — use the universal PC-only layout.
					all_layouts[i] = push_constant_bind_group_layout;
				}
			} else if (i < set_count) {
				// Check if this set is empty (no uniforms defined in GLSL).
				// E.g., CanvasShaderRD has sets 0, 2, 3 but no set 1.
				bool is_empty_set = (i >= (uint32_t)shader->bind_group_infos.size() ||
						shader->bind_group_infos[i].entries.is_empty());
				if (is_empty_set) {
					all_layouts[i] = empty_bind_group_layout;
					shader->gap_bind_group_indices.push_back(i);
				} else {
					all_layouts[i] = shader->bind_group_layouts[i];
				}
			} else {
				// Gap slot — use empty layout and record for pre-binding at draw time.
				all_layouts[i] = empty_bind_group_layout;
				shader->gap_bind_group_indices.push_back(i);
			}
		}

		WGPUPipelineLayoutDescriptor pl_desc = {};
		pl_desc.bindGroupLayoutCount = total_groups;
		pl_desc.bindGroupLayouts = all_layouts.size() > 0 ? all_layouts.ptr() : nullptr;

		// Label the pipeline layout for JS-side patch logs.
		String _pl_label = "plyt:" + shader->name;
		CharString _pl_label_cs = _pl_label.utf8();
		pl_desc.label = { _pl_label_cs.get_data(), WGPU_STRLEN };

		shader->pipeline_layout = wgpuDeviceCreatePipelineLayout(device, &pl_desc);
		if (shader->pipeline_layout == nullptr) {
			error_text = "WebGPU: wgpuDeviceCreatePipelineLayout failed.";
			goto cleanup;
		}

		if (detected_override_declarations || shader_refl.specialization_constants.is_empty()) {
			// Pipeline constants specialize WGSL directly. Only the fallback path
			// needs raw SPIR-V; keeping it for every Forward+ variant retains a
			// second, decompressed copy of the shader cache throughout gameplay.
			for (PackedByteArray &spirv : shader->stage_spirv) {
				spirv.clear();
			}
		}

		return true;

	} // End block scope.

cleanup:
	// shader_free owns any partially initialized resources. Keep the stable
	// ShaderID valid so callers can report the failure and release it normally.
	ERR_FAIL_V_MSG(false, error_text);
}

uint32_t RenderingDeviceDriverWebGPU::shader_get_layout_hash(ShaderID p_shader) {
	WGShader *shader = (WGShader *)(p_shader.id);
	if (!shader) {
		return 0;
	}
	// The identity must be available before lazy layout initialization and stay
	// stable afterwards. Layouts are private to their WGShader.
	return (uint32_t)(uint64_t)(void *)shader;
}

void RenderingDeviceDriverWebGPU::shader_free(ShaderID p_shader) {
	WGShader *shader = (WGShader *)(p_shader.id);
	ERR_FAIL_NULL(shader);
	for (int i = 0; i < 6; i++) {
		if (shader->stage_modules[i]) {
			wgpuShaderModuleRelease(shader->stage_modules[i]);
			shader->stage_modules[i] = nullptr;
		}
	}
	if (shader->pipeline_layout) {
		wgpuPipelineLayoutRelease(shader->pipeline_layout);
	}
	for (WGPUBindGroupLayout &layout : shader->bind_group_layouts) {
		if (layout) {
			wgpuBindGroupLayoutRelease(layout);
		}
	}
	if (shader->merged_pc_group_layout) {
		wgpuBindGroupLayoutRelease(shader->merged_pc_group_layout);
	}
	delete shader;
}

void RenderingDeviceDriverWebGPU::shader_destroy_modules(ShaderID p_shader) {
	WGShader *shader = (WGShader *)(p_shader.id);
	ERR_FAIL_NULL(shader);
	// Uniform sets may still be created after modules are discarded. Preserve
	// their layout even when no pipeline has initialized this shader yet.
	ERR_FAIL_COND(!_ensure_shader_layout(shader));
	for (int i = 0; i < 6; i++) {
		shader->stage_wgsl[i] = CharString();
		if (shader->stage_modules[i]) {
			wgpuShaderModuleRelease(shader->stage_modules[i]);
			shader->stage_modules[i] = nullptr;
		}
	}
	shader->module = nullptr;
}

// =============================================================================
// UNIFORM SET
// =============================================================================

RDD::UniformSetID RenderingDeviceDriverWebGPU::uniform_set_create(VectorView<BoundUniform> p_uniforms, ShaderID p_shader, uint32_t p_set_index, int p_linear_pool_index) {
	WGShader *shader = (WGShader *)(p_shader.id);
	ERR_FAIL_NULL_V(shader, UniformSetID());
	ERR_FAIL_COND_V(!_ensure_shader_layout(shader), UniformSetID());
	ERR_FAIL_COND_V(p_set_index >= (uint32_t)shader->bind_group_layouts.size(), UniformSetID());

	WGPUBindGroupLayout layout = shader->bind_group_layouts[p_set_index];
	ERR_FAIL_NULL_V(layout, UniformSetID());

	// If this set is also the push constant group AND the shader has a merged layout
	// (PC ring buffer + material uniforms combined), switch to the merged layout.
	// We will also inject a PC ring buffer entry into the entries array below.
	const bool is_pc_group = (shader->push_constant_size > 0 &&
			p_set_index == shader->push_constant_bind_group &&
			shader->merged_pc_group_layout != nullptr);
	if (is_pc_group) {
		layout = shader->merged_pc_group_layout;
	}

	// Each BoundUniform may expand to one or two WGPUBindGroupEntry items.
	LocalVector<WGPUBindGroupEntry> entries;
	entries.reserve(p_uniforms.size() * 2);

	// Allocate the uniform set early so texture handlers can store temp views.
	WGUniformSet *us = new WGUniformSet();
	us->set_index = p_set_index;

	// Track WGPUBuffer handles that have already been bound as STORAGE_BUFFER in this set.
	// WebGPU forbids aliased writable storage buffer bindings in a single dispatch
	// (Vulkan allows this via barriers). When the same buffer appears a second time,
	// redirect it to aliasing_stub_buffer so the bind group passes validation.
	HashMap<WGPUBuffer, uint32_t> dup_storage_seen; // buffer handle → first uniform index

	for (uint32_t i = 0; i < p_uniforms.size(); i++) {
		const BoundUniform &uniform = p_uniforms[i];
		// WebGPU has no immutable sampler concept — always provide the sampler
		// in the bind group (unlike Vulkan where it's baked into the pipeline layout).

		switch (uniform.type) {
			case UNIFORM_TYPE_SAMPLER: {
				// Tint flattens binding arrays to single resources, so only provide
				// the first sampler. Multiple IDs at the same binding means a
				// binding array which is reduced to 1 element.
				if (uniform.ids.size() > 0) {
					WGPUBindGroupEntry entry = {};
					entry.binding = uniform.binding * 2;
					entry.sampler = (WGPUSampler)(uniform.ids[0].id);
					us->bound_samplers[entry.binding] = entry.sampler;
					entry.sampler = _compatible_sampler(entry.sampler, shader, p_set_index, entry.binding);
					entries.push_back(entry);
				}
			} break;

			case UNIFORM_TYPE_TEXTURE:
			case UNIFORM_TYPE_INPUT_ATTACHMENT: {
				// Tint flattens binding arrays to single resources.
				// Only provide the first texture for array bindings.
				WGPUTextureViewDimension expected_dim = WGPUTextureViewDimension_Undefined;
				WGPUTextureSampleType expected_sample = WGPUTextureSampleType_Undefined;
				if (p_set_index < (uint32_t)shader->bind_group_infos.size()) {
					for (const auto &bge : shader->bind_group_infos[p_set_index].entries) {
						if (bge.layout_entry.binding == uniform.binding * 2) {
							expected_dim = bge.layout_entry.texture.viewDimension;
							expected_sample = bge.layout_entry.texture.sampleType;
							break;
						}
					}
				}
				if (uniform.ids.size() > 0) {
					WGTexture *tex = (WGTexture *)(uniform.ids[0].id);
					if (tex != nullptr) {
						WGPUBindGroupEntry entry = {};
						entry.binding = uniform.binding * 2;

						// Fix depth/float mismatch: if layout expects Float but
						// texture has a depth format (common with Godot's depth
						// fallback textures), substitute a float fallback texture.
						if (expected_sample == WGPUTextureSampleType_Depth && _is_depth_format(tex->format)) {
							entry.textureView = _create_depth_sample_view(tex, expected_dim);
							us->temp_views.push_back(entry.textureView);
						} else if ((expected_sample == WGPUTextureSampleType_Float || expected_sample == WGPUTextureSampleType_UnfilterableFloat) &&
								_is_depth_format(tex->format) &&
								fallback_float_texture_view != nullptr) {
							// Also check if we need cube dimension for the depth fallback.
							if (expected_dim == WGPUTextureViewDimension_Cube && fallback_cube_texture_view != nullptr) {
								entry.textureView = fallback_cube_texture_view;
							} else {
								entry.textureView = fallback_float_texture_view;
							}
						} else if (expected_sample == WGPUTextureSampleType_Float &&
								!float32_filterable_supported &&
								_is_float32_format(tex->format) &&
								fallback_float_texture_view != nullptr) {
							// R32Float/RG32Float/RGBA32Float textures are unfilterable
							// without the float32-filterable feature (e.g., Android Chrome
							// on Adreno). Substitute a filterable RGBA8 fallback to avoid
							// validation errors. The texture data is lost but rendering
							// continues without GPU errors.
							if (expected_dim == WGPUTextureViewDimension_Cube && fallback_cube_texture_view != nullptr) {
								entry.textureView = fallback_cube_texture_view;
							} else {
								entry.textureView = fallback_float_texture_view;
							}
						} else if (expected_dim != WGPUTextureViewDimension_Undefined &&
								expected_dim != tex->view_dimension) {
							// Fix dimension mismatch: if the layout expects a different dimension
							// than the texture's default view (e.g., 2D vs Cube), create a
							// compatible view or use a fallback texture.
							if (expected_dim == WGPUTextureViewDimension_Cube && tex->layers < 6 &&
									fallback_cube_texture_view != nullptr) {
								// Can't create a cube view from a texture with < 6 layers.
								entry.textureView = fallback_cube_texture_view;
							} else if (tex->view_source != nullptr) {
								// Use slice base offsets so slice views don't
								// silently remap to mip 0 / layer 0 of the parent.
								WGPUTextureViewDescriptor vd = {};
								vd.format = tex->format;
								vd.dimension = expected_dim;
								vd.baseMipLevel = tex->base_mipmap;
								vd.mipLevelCount = tex->mipmaps;
								vd.baseArrayLayer = tex->base_layer;
								vd.arrayLayerCount = (expected_dim == WGPUTextureViewDimension_2D) ? 1 : tex->layers;
								vd.aspect = WGPUTextureAspect_All;
								WGPUTextureView fixed_view = wgpuTextureCreateView(tex->view_source, &vd);
								if (fixed_view) {
									entry.textureView = fixed_view;
									us->temp_views.push_back(fixed_view);
								} else {
									entry.textureView = tex->default_view;
								}
							} else {
								entry.textureView = tex->default_view;
							}
						} else {
							entry.textureView = tex->default_view;
						}
						us->bound_textures[entry.binding] = tex;
						entries.push_back(entry);
					}
				}
			} break;

			case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE: {
				// Godot pairs sampler+texture as ids[j*2] / ids[j*2+1].
				// WebGPU needs separate sampler and texture entries.
				// Sampler at binding*2+j*2+0, texture at binding*2+j*2+1 (matches layout and SPIR-V preprocessor).
				// Look up expected texture dimension and sample type from the shader layout.
				WGPUTextureViewDimension swt_expected_dim = WGPUTextureViewDimension_Undefined;
				WGPUTextureSampleType swt_expected_sample = WGPUTextureSampleType_Undefined;
				bool swt_expected_ms = false;
				// When the sampler half does not exist (multisampled combined sampler),
				// the texture lives at the sampler's slot and nothing is bound at +1.
				bool swt_collapsed = false;
				if (p_set_index < (uint32_t)shader->bind_group_infos.size()) {
					uint32_t tex_binding = uniform.binding * 2 + 1;
					for (const auto &bge : shader->bind_group_infos[p_set_index].entries) {
						if (bge.combined_collapsed_to_texture &&
								bge.layout_entry.binding == uniform.binding * 2 + 0) {
							swt_collapsed = true;
							swt_expected_dim = bge.layout_entry.texture.viewDimension;
							swt_expected_sample = bge.layout_entry.texture.sampleType;
							swt_expected_ms = (bool)bge.layout_entry.texture.multisampled;
							break;
						}
						if (bge.layout_entry.binding == tex_binding) {
							swt_expected_dim = bge.layout_entry.texture.viewDimension;
							swt_expected_sample = bge.layout_entry.texture.sampleType;
							swt_expected_ms = (bool)bge.layout_entry.texture.multisampled;
							break;
						}
					}
				}
				for (uint32_t j = 0; j < uniform.ids.size() / 2; j++) {
					WGPUSampler sampler = (WGPUSampler)(uniform.ids[j * 2 + 0].id);
					WGTexture *tex = (WGTexture *)(uniform.ids[j * 2 + 1].id);
					if (sampler && !swt_collapsed) {
						WGPUBindGroupEntry se = {};
						se.binding = uniform.binding * 2 + j * 2 + 0;
						us->bound_samplers[se.binding] = sampler;
						se.sampler = _compatible_sampler(sampler, shader, p_set_index, se.binding);
						entries.push_back(se);
					}
					if (tex && tex->default_view) {
						WGPUBindGroupEntry te = {};
						// Collapsed pairs put the texture where the sampler would have gone.
						te.binding = uniform.binding * 2 + j * 2 + (swt_collapsed ? 0 : 1);
						// An MSAA float slot needs an MSAA-compatible fallback on a
						// sample-count or format mismatch. Typed depth slots can sample
						// the actual depth attachment, including MSAA resolve inputs.
						bool tex_is_ms = (tex->sample_count > 1);
						if (swt_expected_ms && (!tex_is_ms || (_is_depth_format(tex->format) && swt_expected_sample != WGPUTextureSampleType_Depth)) &&
								fallback_ms_texture_view != nullptr) {
							te.textureView = fallback_ms_texture_view;
						} else if (swt_expected_sample == WGPUTextureSampleType_Depth && _is_depth_format(tex->format)) {
							te.textureView = _create_depth_sample_view(tex, swt_expected_dim);
							us->temp_views.push_back(te.textureView);
						} else if (_is_depth_format(tex->format) && swt_expected_sample != WGPUTextureSampleType_Depth && fallback_float_texture_view != nullptr) {
							// A float-only binding still needs a compatible fallback,
							// but typed depth inputs must receive the actual attachment.
							if (swt_expected_dim == WGPUTextureViewDimension_Cube && fallback_cube_texture_view != nullptr) {
								te.textureView = fallback_cube_texture_view;
							} else {
								te.textureView = fallback_float_texture_view;
							}
						} else if (swt_expected_sample == WGPUTextureSampleType_Float &&
								!float32_filterable_supported &&
								_is_float32_format(tex->format) &&
								fallback_float_texture_view != nullptr) {
							// R32Float/RG32Float/RGBA32Float unfilterable without feature.
							if (swt_expected_dim == WGPUTextureViewDimension_Cube && fallback_cube_texture_view != nullptr) {
								te.textureView = fallback_cube_texture_view;
							} else {
								te.textureView = fallback_float_texture_view;
							}
						} else if (swt_expected_dim != WGPUTextureViewDimension_Undefined &&
								swt_expected_dim != tex->view_dimension) {
							// Fix dimension mismatch (e.g., Cube↔2D with fallback textures).
							if (swt_expected_dim == WGPUTextureViewDimension_Cube && tex->layers < 6 &&
									fallback_cube_texture_view != nullptr) {
								te.textureView = fallback_cube_texture_view;
							} else if (tex->view_source != nullptr) {
								// Use slice base offsets so slice views don't
								// silently remap to mip 0 / layer 0 of the parent.
								WGPUTextureViewDescriptor vd = {};
								vd.format = tex->format;
								vd.dimension = swt_expected_dim;
								vd.baseMipLevel = tex->base_mipmap;
								vd.mipLevelCount = tex->mipmaps;
								vd.baseArrayLayer = tex->base_layer;
								vd.arrayLayerCount = (swt_expected_dim == WGPUTextureViewDimension_2D) ? 1 : tex->layers;
								vd.aspect = WGPUTextureAspect_All;
								WGPUTextureView fixed_view = wgpuTextureCreateView(tex->view_source, &vd);
								if (fixed_view) {
									te.textureView = fixed_view;
									us->temp_views.push_back(fixed_view);
								} else {
									te.textureView = tex->default_view;
								}
							} else {
								te.textureView = tex->default_view;
							}
						} else {
							te.textureView = tex->default_view;
						}
						us->bound_textures[te.binding] = tex;
						entries.push_back(te);
					}
				}
			} break;

			case UNIFORM_TYPE_IMAGE: {
				// Tint flattens binding arrays to single resources.
				// Only provide the first image for array bindings.
				if (uniform.ids.size() > 0) {
					WGTexture *tex = (WGTexture *)(uniform.ids[0].id);
					if (tex != nullptr) {
						WGPUBindGroupEntry entry = {};
						entry.binding = uniform.binding * 2;
						entry.textureView = tex->default_view;
						us->bound_textures[entry.binding] = tex;
						entries.push_back(entry);
					}
				}
			} break;

			case UNIFORM_TYPE_UNIFORM_BUFFER: {
				WGBuffer *buf = (WGBuffer *)(uniform.ids[0].id);
				ERR_CONTINUE_MSG(buf == nullptr, "WebGPU: null buffer in uniform set.");
				WGPUBindGroupEntry entry = {};
				entry.binding = uniform.binding * 2; // Preprocessing doubles all non-combined bindings.
				entry.buffer = buf->handle;
				entry.offset = 0;
				entry.size = buf->size;
				entries.push_back(entry);
			} break;

			case UNIFORM_TYPE_STORAGE_BUFFER: {
				WGBuffer *buf = (WGBuffer *)(uniform.ids[0].id);
				ERR_CONTINUE_MSG(buf == nullptr, "WebGPU: null buffer in storage uniform.");
				WGPUBindGroupEntry entry = {};
				entry.binding = uniform.binding * 2; // Preprocessing doubles all non-combined bindings.
				entry.offset = 0;
				// Alias detection: if this exact WGPUBuffer handle was already added as a
				// storage binding in this set, redirect the duplicate to the stub buffer.
				// This avoids the WebGPU "writable storage buffer aliasing" validation error
				// that fires when e.g. the particle system passes the same buffer for both
				// SourceEmission (binding 2) and DestEmission (binding 3).
				if (aliasing_stub_buffer && dup_storage_seen.has(buf->handle)) {
					static bool alias_stub_logged = false;
					if (!alias_stub_logged) {
						alias_stub_logged = true;
						WEBGPU_DIAG({ console.warn('[ALIAS-STUB] Writable storage buffer aliasing at set=' + $0 + ' binding=' + $1 + ', redirected to stub buffer'); }, (int)p_set_index, (int)uniform.binding);
					}
					entry.buffer = aliasing_stub_buffer;
					entry.size = ALIASING_STUB_BUFFER_SIZE;
				} else {
					dup_storage_seen[buf->handle] = i;
					entry.buffer = buf->handle;
					entry.size = buf->size;
				}
				entries.push_back(entry);
			} break;

			case UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC:
			case UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC: {
				WGBuffer *buf = (WGBuffer *)(uniform.ids[0].id);
				ERR_CONTINUE_MSG(buf == nullptr, "WebGPU: null buffer in dynamic uniform.");
				WGPUBindGroupEntry entry = {};
				entry.binding = uniform.binding * 2;
				entry.buffer = buf->handle;
				entry.offset = 0;
				// Task 7.5: For dynamic persistent buffers, bind ONE slice (per_frame_size),
				// not the full physical allocation. The rest of the buffer holds the other
				// frames' slices, reached via the dynamic offset at bind time.
				if (buf->is_dynamic() && buf->per_frame_size > 0) {
					entry.size = buf->per_frame_size;
					us->dynamic_buffers.push_back(buf);
				} else {
					entry.size = buf->size;
				}
				entries.push_back(entry);
			} break;

			case UNIFORM_TYPE_TEXTURE_BUFFER:
			case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER: {
				// Tint converts texture buffers to uniform/storage buffers. Bind as buffer.
				WGBuffer *buf = (WGBuffer *)(uniform.ids[0].id);
				ERR_CONTINUE_MSG(buf == nullptr, "WebGPU: null buffer in texture buffer uniform.");
				WGPUBindGroupEntry entry = {};
				entry.binding = uniform.binding * 2;
				entry.buffer = buf->handle;
				entry.offset = 0;
				entry.size = buf->size;
				entries.push_back(entry);
			} break;

			case UNIFORM_TYPE_IMAGE_BUFFER: {
				WGBuffer *buf = (WGBuffer *)(uniform.ids[0].id);
				ERR_CONTINUE_MSG(buf == nullptr, "WebGPU: null buffer in image buffer uniform.");
				WGPUBindGroupEntry entry = {};
				entry.binding = uniform.binding * 2;
				entry.buffer = buf->handle;
				entry.offset = 0;
				entry.size = buf->size;
				entries.push_back(entry);
			} break;

			default: {
				WARN_PRINT_ONCE(vformat("WebGPU: unhandled uniform type %d in uniform_set_create.", (int)uniform.type));
			} break;
		}
	}

	// Add depth alias bind group entries: for each depth alias binding, provide
	// the same texture view as the paired depth texture at (alias_binding - 1).
	for (const KeyValue<uint32_t, uint32_t> &kv : shader->depth_alias_bindings) {
		uint32_t alias_grp = kv.key >> 16;
		uint32_t alias_bnd = kv.key & 0xFFFF;
		uint32_t depth_bnd = kv.value;
		if (alias_grp != p_set_index) {
			continue;
		}
		// Find the texture view from the depth texture entry.
		WGPUTextureView alias_view = nullptr;
		for (const auto &e : entries) {
			if (e.binding == depth_bnd && e.textureView != nullptr) {
				alias_view = e.textureView;
				break;
			}
		}
		if (alias_view) {
			WGPUBindGroupEntry alias_entry = {};
			alias_entry.binding = alias_bnd;
			// The alias is supposed to sample depth as Float, but alias_view may
			// point at a Depth-format texture. Substitute the float fallback.
			if (alias_view == fallback_float_texture_view) {
				alias_entry.textureView = alias_view; // Already substituted.
			} else {
				// Check if the source texture view came from a depth-format texture.
				// We can't query the view's format, so check if the alias BGL expects Float.
				// For safety, always use fallback for depth alias entries since
				// they always represent Float sampling of depth data.
				if (fallback_float_texture_view != nullptr) {
					alias_entry.textureView = fallback_float_texture_view;
				} else {
					alias_entry.textureView = alias_view;
				}
			}
			entries.push_back(alias_entry);
		}
	}

	// Allocate first; the snapshot is recorded at dispatch time, after any
	// preceding GPU writes and after variant adaptation has finished.
	for (const KeyValue<uint32_t, uint32_t> &split : shader->rw_storage_splits) {
		if ((split.key >> 16) != p_set_index) {
			continue;
		}
		WGPUBindGroupEntry entry = {};
		entry.binding = split.value;
		entry.textureView = _get_rw_shadow_view(us, split.key & 0xFFFF);
		if (entry.textureView) {
			entries.push_back(entry);
		}
	}

	// If this is the merged PC group, inject the push constant ring buffer at PUSH_CONSTANT_RING_BINDING.
	// Dynamic offset is 0 here; _flush_push_constants will rebind with the correct offset.
	if (is_pc_group) {
		WGPUBindGroupEntry pc_entry = {};
		pc_entry.binding = PUSH_CONSTANT_RING_BINDING;
		pc_entry.buffer = push_constant_ring_buffer;
		pc_entry.offset = 0;
		pc_entry.size = PUSH_CONSTANT_SLOT_ALIGNMENT;
		entries.push_back(pc_entry);
	}

	// Log any duplicate binding indices in bind group entries.
	for (uint32_t a = 0; a < entries.size(); a++) {
		for (uint32_t b = a + 1; b < entries.size(); b++) {
			if (entries[a].binding == entries[b].binding) {
				WEBGPU_DIAG({ console.error('[BG-DUP] set=' + $0 + ' binding=' + $1 + ' idx_a=' + $2 + ' idx_b=' + $3); }, (int)p_set_index, (int)entries[a].binding, (int)a, (int)b);
			}
		}
	}

	WGPUBindGroupDescriptor bg_desc = {};
	bg_desc.layout = layout;
	bg_desc.entryCount = entries.size();
	bg_desc.entries = entries.size() > 0 ? entries.ptr() : nullptr;

	// Dawn answers a failed creation with a non-null INVALID object; without an
	// error scope the failure only surfaces frames later as an anonymous
	// per-frame "[Invalid BindGroup]" storm. Catch it here and name the culprit.
	wgpuDevicePushErrorScope(device, WGPUErrorFilter_Validation);
	WGPUBindGroup bg = wgpuDeviceCreateBindGroup(device, &bg_desc);
	{
		struct BGScopeCtx {
			CharString shader_name;
			uint32_t set_index;
		};
		BGScopeCtx *ctx = memnew(BGScopeCtx);
		ctx->shader_name = shader->name.utf8();
		ctx->set_index = p_set_index;
		WGPUPopErrorScopeCallbackInfo cb = {};
		cb.mode = WGPUCallbackMode_AllowSpontaneous;
		cb.callback = [](WGPUPopErrorScopeStatus p_status, WGPUErrorType p_type, WGPUStringView p_message, void *p_userdata1, void *p_userdata2) {
			BGScopeCtx *c = (BGScopeCtx *)p_userdata1;
			if (p_type != WGPUErrorType_NoError) {
#ifdef __EMSCRIPTEN__
				EM_ASM({ console.error('[BINDGROUP-FAIL] shader=' + UTF8ToString($0) + ' set=' + $1 + ' : ' + UTF8ToString($2, $3)); }, c->shader_name.get_data(), (int)c->set_index, p_message.data, (int)p_message.length);
#else
				String message = String::utf8(p_message.data, p_message.length == WGPU_STRLEN ? -1 : (int)p_message.length);
				ERR_PRINT(vformat("[BINDGROUP-FAIL] shader=%s set=%d: %s", String::utf8(c->shader_name.get_data()), c->set_index, message));
#endif
			}
			memdelete(c);
		};
		cb.userdata1 = ctx;
		wgpuDevicePopErrorScope(device, cb);
	}
	if (bg == nullptr) {
		delete us;
		ERR_FAIL_V_MSG(UniformSetID(), "WebGPU: wgpuDeviceCreateBindGroup failed.");
	}

	us->handle = bg;
	// Cache entries and source shader for potential BGL rebinding.
	us->cached_entries.resize(entries.size());
	for (uint32_t i = 0; i < entries.size(); i++) {
		us->cached_entries[i] = entries[i];
	}
	us->source_shader = shader;
	return UniformSetID(us);
}

WGPUTextureView RenderingDeviceDriverWebGPU::_get_rw_shadow_view(WGUniformSet *p_us, uint32_t p_write_binding) {
	for (const WGUniformSet::RWShadow &shadow : p_us->rw_shadows) {
		if (shadow.write_binding == p_write_binding) {
			return shadow.view;
		}
	}
	WGTexture **source = p_us->bound_textures.getptr(p_write_binding);
	ERR_FAIL_NULL_V(source, nullptr);
	WGTexture *tex = *source;
	ERR_FAIL_COND_V(tex->sample_count != 1, nullptr);

	WGUniformSet::RWShadow shadow;
	shadow.write_binding = p_write_binding;
	shadow.source = tex->gpu_handle();
	shadow.width = tex->width;
	shadow.height = tex->height;
	shadow.is_3d = tex->dimension == WGPUTextureDimension_3D;
	shadow.depth_or_layers = shadow.is_3d ? tex->depth : tex->layers;
	shadow.base_mip = tex->base_mipmap;
	shadow.base_layer = tex->base_layer;
	shadow.mip_count = tex->mipmaps;
	WGPUTextureDescriptor desc = {};
	desc.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
	desc.dimension = tex->dimension;
	desc.size = { shadow.width, shadow.height, shadow.depth_or_layers };
	desc.format = tex->format;
	desc.mipLevelCount = shadow.mip_count;
	desc.sampleCount = 1;
	shadow.texture = wgpuDeviceCreateTexture(device, &desc);
	ERR_FAIL_NULL_V(shadow.texture, nullptr);
	WGPUTextureViewDescriptor view_desc = {};
	view_desc.format = tex->format;
	view_desc.dimension = tex->view_dimension;
	view_desc.mipLevelCount = shadow.mip_count;
	view_desc.arrayLayerCount = shadow.is_3d ? 1 : tex->layers;
	view_desc.aspect = WGPUTextureAspect_All;
	shadow.view = wgpuTextureCreateView(shadow.texture, &view_desc);
	if (!shadow.view) {
		wgpuTextureRelease(shadow.texture);
		ERR_FAIL_V_MSG(nullptr, "WebGPU: cannot create read/write storage snapshot view.");
	}
	p_us->rw_shadows.push_back(shadow);
	return shadow.view;
}

void RenderingDeviceDriverWebGPU::_refresh_compute_shadows(WGCommandBuffer *p_cmd) {
	WGPipelineWrapper *pipeline = p_cmd->render_state.current_pipeline;
	if (!pipeline || !pipeline->shader || pipeline->shader->rw_storage_splits.is_empty()) {
		return;
	}
	WGShader *shader = pipeline->shader;
	bool copying = false;
	for (const KeyValue<uint32_t, uint32_t> &split : shader->rw_storage_splits) {
		const uint32_t set = split.key >> 16;
		if (set >= WGCommandBuffer::MAX_BIND_GROUPS || !p_cmd->compute_uniform_sets[set]) {
			continue;
		}
		WGUniformSet *us = p_cmd->compute_uniform_sets[set];
		for (const WGUniformSet::RWShadow &shadow : us->rw_shadows) {
			if (shadow.write_binding != (split.key & 0xFFFF)) {
				continue;
			}
			if (!copying) {
				p_cmd->end_active_encoder();
				copying = true;
				perf.shadow_pass_restarts++;
			}
			for (uint32_t mip = 0; mip < shadow.mip_count; mip++) {
				WGPUTexelCopyTextureInfo src = {};
				src.texture = shadow.source;
				src.mipLevel = shadow.base_mip + mip;
				src.origin.z = shadow.base_layer;
				src.aspect = WGPUTextureAspect_All;
				WGPUTexelCopyTextureInfo dst = {};
				dst.texture = shadow.texture;
				dst.mipLevel = mip;
				dst.aspect = WGPUTextureAspect_All;
				WGPUExtent3D extent = { MAX(1u, shadow.width >> mip), MAX(1u, shadow.height >> mip),
					shadow.is_3d ? MAX(1u, shadow.depth_or_layers >> mip) : shadow.depth_or_layers };
				wgpuCommandEncoderCopyTextureToTexture(p_cmd->encoder, &src, &dst, &extent);
				perf.shadow_copies++;
			}
			break;
		}
	}
	if (!copying) {
		return;
	}
	// At most one restart per dispatch, even when several sets need snapshots.
	// Dispatch only reaches here after the async readiness check. Every bound
	// read/write split may write its source, so a new snapshot is required for
	// the next dispatch; binding a set repeatedly does not copy anything.
	WGPUComputePassDescriptor desc = {};
	p_cmd->compute_encoder = wgpuCommandEncoderBeginComputePass(p_cmd->encoder, &desc);
	p_cmd->active_encoder = WGCommandBuffer::COMPUTE;
	wgpuComputePassEncoderSetPipeline(p_cmd->compute_encoder, pipeline->compute_handle);
	for (uint32_t i = 0; i < WGCommandBuffer::MAX_BIND_GROUPS; i++) {
		const auto &state = p_cmd->last_bound_state[i];
		if (state.group) {
			wgpuComputePassEncoderSetBindGroup(p_cmd->compute_encoder, i, state.group, state.dynamic_offset_count, state.dynamic_offsets);
		}
		p_cmd->bound_bind_groups[i] = nullptr;
	}
	for (uint32_t gap : shader->gap_bind_group_indices) {
		wgpuComputePassEncoderSetBindGroup(p_cmd->compute_encoder, gap, empty_bind_group, 0, nullptr);
	}
}

WGPUBindGroup RenderingDeviceDriverWebGPU::_get_compatible_bind_group(WGUniformSet *p_us, WGShader *p_target_shader, uint32_t p_set_idx) {
	// Fast path: same shader or no shader info.
	if (!p_target_shader || p_us->source_shader == p_target_shader) {
		return p_us->handle;
	}
	if (p_set_idx >= (uint32_t)p_target_shader->bind_group_layouts.size()) {
		return p_us->handle;
	}

	// Check if the pipeline shader uses the same BGL or a merged PC layout.
	WGPUBindGroupLayout target_layout = p_target_shader->bind_group_layouts[p_set_idx];
	if (p_target_shader->merged_pc_group_layout && p_set_idx == p_target_shader->push_constant_bind_group) {
		target_layout = p_target_shader->merged_pc_group_layout;
	}

	// If source shader uses the same BGL, no rebind needed.
	WGPUBindGroupLayout source_layout = nullptr;
	if (p_us->source_shader && p_set_idx < (uint32_t)p_us->source_shader->bind_group_layouts.size()) {
		source_layout = p_us->source_shader->bind_group_layouts[p_set_idx];
		if (p_us->source_shader->merged_pc_group_layout && p_set_idx == p_us->source_shader->push_constant_bind_group) {
			source_layout = p_us->source_shader->merged_pc_group_layout;
		}
	}
	if (source_layout == target_layout) {
		return p_us->handle;
	}

	// Check rebind cache.
	if (p_us->rebind_cache.has(target_layout)) {
		return p_us->rebind_cache[target_layout];
	}

	// Build adapted entries: copy cached entries and fix sampler type mismatches.
	LocalVector<WGPUBindGroupEntry> adapted;
	adapted.resize(p_us->cached_entries.size());
	for (uint32_t i = 0; i < p_us->cached_entries.size(); i++) {
		adapted[i] = p_us->cached_entries[i];
	}

	// Adapt from the original resources, not a fallback view or non-filtering
	// sampler twin selected for the source shader. A shared uniform set can move
	// between exact-fetch and filtered variants in either direction.
	if (p_set_idx < (uint32_t)p_target_shader->bind_group_infos.size()) {
		for (auto &entry : adapted) {
			if (entry.sampler != nullptr) {
				const WGPUSampler *original = p_us->bound_samplers.getptr(entry.binding);
				entry.sampler = _compatible_sampler(original ? *original : entry.sampler, p_target_shader, p_set_idx, entry.binding);
			}
			if (entry.textureView == nullptr || !p_us->bound_textures.has(entry.binding)) {
				continue;
			}
			WGTexture *tex = p_us->bound_textures[entry.binding];
			if (!tex) {
				continue;
			}
			WGPUTextureSampleType target_sample = WGPUTextureSampleType_BindingNotUsed;
			WGPUTextureViewDimension target_dim = WGPUTextureViewDimension_Undefined;
			bool target_ms = false;
			for (const auto &bge : p_target_shader->bind_group_infos[p_set_idx].entries) {
				if (bge.layout_entry.binding == entry.binding) {
					target_sample = bge.layout_entry.texture.sampleType;
					target_dim = bge.layout_entry.texture.viewDimension;
					target_ms = bge.layout_entry.texture.multisampled;
					break;
				}
			}
			if (target_sample == WGPUTextureSampleType_BindingNotUsed) {
				continue; // Storage views and injected shadow bindings stay intact.
			}
			if (target_ms && (tex->sample_count == 1 || (_is_depth_format(tex->format) && target_sample != WGPUTextureSampleType_Depth)) && fallback_ms_texture_view) {
				entry.textureView = fallback_ms_texture_view;
				continue;
			}
			if (target_sample == WGPUTextureSampleType_Depth && _is_depth_format(tex->format)) {
				entry.textureView = _create_depth_sample_view(tex, target_dim);
				p_us->temp_views.push_back(entry.textureView);
				continue;
			}
			const bool float_target = target_sample == WGPUTextureSampleType_Float || target_sample == WGPUTextureSampleType_UnfilterableFloat;
			const bool requires_fallback = (float_target && _is_depth_format(tex->format)) ||
					(target_sample == WGPUTextureSampleType_Float && !float32_filterable_supported && _is_float32_format(tex->format));
			if (requires_fallback && fallback_float_texture_view) {
				entry.textureView = target_dim == WGPUTextureViewDimension_Cube && fallback_cube_texture_view ? fallback_cube_texture_view : fallback_float_texture_view;
				continue;
			}
			entry.textureView = tex->default_view;
			if (target_dim != WGPUTextureViewDimension_Undefined && tex->view_dimension != target_dim) {
				// Preserve the original slice offsets when a target uses another
				// view dimension, including after restoring a former fallback.
				WGPUTextureViewDescriptor vd = {};
				vd.format = tex->format;
				vd.dimension = target_dim;
				vd.baseMipLevel = tex->base_mipmap;
				vd.mipLevelCount = tex->mipmaps;
				vd.baseArrayLayer = tex->base_layer;
				vd.arrayLayerCount = target_dim == WGPUTextureViewDimension_2D ? 1 : tex->layers;
				vd.aspect = WGPUTextureAspect_All;
				WGPUTextureView fixed = wgpuTextureCreateView(tex->gpu_handle(), &vd);
				if (fixed) {
					entry.textureView = fixed;
					p_us->temp_views.push_back(fixed);
				}
			}
		}
	}

	// Collect valid binding indices from the target BGL.
	// The target BGL includes entries from bind_group_infos (reflecting Godot uniforms)
	// plus depth alias entries and potentially a push constant entry.
	HashSet<uint32_t> target_bindings;
	if (p_set_idx < (uint32_t)p_target_shader->bind_group_infos.size()) {
		for (const auto &bge : p_target_shader->bind_group_infos[p_set_idx].entries) {
			target_bindings.insert(bge.layout_entry.binding);
			// For SWT, the layout_entry stores the texture binding; the sampler is at binding-1.
			if (bge.godot_type == RDD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE) {
				target_bindings.insert(bge.layout_entry.binding - 1); // Sampler binding.
			}
		}
	}
	// Add depth alias bindings.
	for (const KeyValue<uint32_t, uint32_t> &kv : p_target_shader->depth_alias_bindings) {
		uint32_t alias_grp = kv.key >> 16;
		uint32_t alias_bnd = kv.key & 0xFFFF;
		if (alias_grp == p_set_idx) {
			target_bindings.insert(alias_bnd);
		}
	}
	// Add rw_storage shadow read bindings.
	for (const KeyValue<uint32_t, uint32_t> &kv : p_target_shader->rw_storage_splits) {
		uint32_t split_grp = kv.key >> 16;
		if (split_grp == p_set_idx) {
			target_bindings.insert(kv.value);
		}
	}
	// Add push constant ring buffer binding if this is the PC group.
	if (p_target_shader->merged_pc_group_layout && p_set_idx == p_target_shader->push_constant_bind_group) {
		target_bindings.insert(PUSH_CONSTANT_RING_BINDING);
	}

	// Filter adapted entries: only keep entries whose binding exists in the target BGL.
	LocalVector<WGPUBindGroupEntry> filtered;
	for (const auto &e : adapted) {
		if (target_bindings.has(e.binding)) {
			filtered.push_back(e);
		}
	}

	// A target variant may require a split absent from the source layout. Build
	// its read binding before dispatch refresh, including on the first use.
	for (const KeyValue<uint32_t, uint32_t> &split : p_target_shader->rw_storage_splits) {
		if ((split.key >> 16) != p_set_idx) {
			continue;
		}
		WGPUBindGroupEntry shadow_entry = {};
		shadow_entry.binding = split.value;
		shadow_entry.textureView = _get_rw_shadow_view(p_us, split.key & 0xFFFF);
		bool replaced = false;
		for (auto &entry : filtered) {
			if (entry.binding == shadow_entry.binding) {
				entry = shadow_entry;
				replaced = true;
				break;
			}
		}
		if (!replaced && shadow_entry.textureView) {
			filtered.push_back(shadow_entry);
		}
	}

	// Create re-bound bind group with target layout.
	perf.bind_group_cache_misses++;
	WGPUBindGroupDescriptor desc = {};
	desc.layout = target_layout;
	desc.entryCount = filtered.size();
	desc.entries = filtered.size() > 0 ? filtered.ptr() : nullptr;
	WGPUBindGroup bg = wgpuDeviceCreateBindGroup(device, &desc);
	if (!bg) {
		WARN_PRINT(vformat("WebGPU: bind group rebind failed for set=%d src=%s tgt=%s entries=%d",
				(int)p_set_idx,
				p_us->source_shader ? p_us->source_shader->name : String("null"),
				p_target_shader->name,
				(int)filtered.size()));
	}
	// Retain the cache key itself. In emdawnwebgpu a bind group keeps the JS
	// layout alive, but does not retain its C wrapper. Freeing the target shader
	// could otherwise recycle that wrapper address into a false cache hit.
	wgpuBindGroupLayoutAddRef(target_layout);
	p_us->rebind_cache[target_layout] = bg; // Cache even if null.
	return bg ? bg : p_us->handle;
}

void RenderingDeviceDriverWebGPU::uniform_set_free(UniformSetID p_uniform_set) {
	WGUniformSet *us = (WGUniformSet *)(p_uniform_set.id);
	ERR_FAIL_NULL(us);
	for (WGPUTextureView v : us->temp_views) {
		if (v) {
			wgpuTextureViewRelease(v);
		}
	}
	for (const WGUniformSet::RWShadow &shadow : us->rw_shadows) {
		wgpuTextureViewRelease(shadow.view);
		wgpuTextureDestroy(shadow.texture);
		wgpuTextureRelease(shadow.texture);
	}
	// Release cached rebind bind groups.
	for (const KeyValue<WGPUBindGroupLayout, WGPUBindGroup> &kv : us->rebind_cache) {
		if (kv.value) {
			wgpuBindGroupRelease(kv.value);
		}
		wgpuBindGroupLayoutRelease(kv.key);
	}
	if (us->handle) {
		wgpuBindGroupRelease(us->handle);
	}
	delete us;
}

uint32_t RenderingDeviceDriverWebGPU::uniform_sets_get_dynamic_offsets(VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count) const {
	// Task 7.5: Pack frame_idx for every dynamic buffer across the given sets into
	// 4-bit slots of a single uint32_t mask. Matches the Vulkan driver's encoding —
	// command_bind_*_uniform_sets reads the same mask and unpacks (frame_idx & 0xF).
	uint32_t mask = 0;
	uint32_t shift = 0;
	for (uint32_t i = 0; i < p_set_count; i++) {
		const WGUniformSet *us = (const WGUniformSet *)p_uniform_sets[i].id;
		if (!us) {
			continue;
		}
		for (const WGBuffer *buf : us->dynamic_buffers) {
			if (!buf) {
				continue;
			}
			mask |= (buf->frame_idx & 0xFu) << shift;
			shift += 4u;
		}
	}
	return mask;
}

void RenderingDeviceDriverWebGPU::command_uniform_set_prepare_for_use(CommandBufferID p_cmd_buffer, UniformSetID p_uniform_set, ShaderID p_shader, uint32_t p_set_index) {
	// No-op: WebGPU doesn't need explicit preparation.
}

// =============================================================================
// TRANSFER
// =============================================================================

void RenderingDeviceDriverWebGPU::command_clear_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, uint64_t p_offset, uint64_t p_size) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(buf);

	cmd->end_active_encoder();

	uint64_t size = (p_size == BUFFER_WHOLE_SIZE) ? (buf->size - p_offset) : p_size;
	size = (size + 3) & ~3ULL; // Must be multiple of 4.
	wgpuCommandEncoderClearBuffer(cmd->encoder, buf->handle, p_offset, size);
}

void RenderingDeviceDriverWebGPU::_stage_pending_upload(WGBuffer *p_buf, uint64_t p_offset, uint64_t p_size) {
	if (p_buf->pending_upload_spans.is_empty()) {
		_staging_upload_queue.push_back(p_buf);
	}
	// One covering span per buffer. A 4KB gap tolerance still left ~1,000
	// writeBuffer calls per dense frame (71.8% of the main thread) — each call
	// costs far more than the dead bytes between spans. RD's staging ring
	// allocates monotonically within a frame, so min/max over the touched
	// region tracks real usage closely; untouched holes re-upload bytes the
	// GPU buffer already holds, which is harmless.
	uint64_t start = p_offset;
	uint64_t end = p_offset + p_size;
	if (p_buf->pending_upload_spans.is_empty()) {
		p_buf->pending_upload_spans.push_back(Pair<uint64_t, uint64_t>(start, end));
		return;
	}
	Pair<uint64_t, uint64_t> &span = p_buf->pending_upload_spans[0];
	span.first = MIN(span.first, start);
	span.second = MAX(span.second, end);
}

void RenderingDeviceDriverWebGPU::_flush_pending_staging_uploads() {
	// Ring first: one writeBuffer covering everything staged since the last
	// flush, whichever destinations it feeds.
	if (upload_ring_used > upload_ring_flushed) {
		wgpuQueueWriteBuffer(queue, upload_ring, upload_ring_flushed,
				upload_ring_cpu + upload_ring_flushed, upload_ring_used - upload_ring_flushed);
		upload_ring_flushed = upload_ring_used;
	}
	// Overflow fallback: buffers that didn't fit the ring this frame.
	for (WGBuffer *buf : _staging_upload_queue) {
		for (const Pair<uint64_t, uint64_t> &span : buf->pending_upload_spans) {
			uint64_t start = span.first & ~3ULL;
			uint64_t end = MIN((span.second + 3) & ~3ULL, buf->size);
			wgpuQueueWriteBuffer(queue, buf->handle, start, buf->shadow_map + start, end - start);
		}
		buf->pending_upload_spans.clear();
	}
	_staging_upload_queue.clear();
}

bool RenderingDeviceDriverWebGPU::_upload_ring_ensure() {
	if (upload_ring) {
		return true;
	}
	// Sized for one dense frame's staged bytes (~21 MB measured at 24 bots)
	// with headroom; a frame that exceeds it spills to the span fallback.
	upload_ring_size = 48ULL * 1024 * 1024;
	WGPUBufferDescriptor desc = {};
	desc.size = upload_ring_size;
	desc.usage = WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst;
	upload_ring = wgpuDeviceCreateBuffer(device, &desc);
	if (!upload_ring) {
		return false;
	}
	upload_ring_cpu = (uint8_t *)memalloc(upload_ring_size);
	return true;
}

void RenderingDeviceDriverWebGPU::command_copy_buffer(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, BufferID p_dst_buffer, VectorView<BufferCopyRegion> p_regions) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGBuffer *src = (WGBuffer *)(p_src_buffer.id);
	WGBuffer *dst = (WGBuffer *)(p_dst_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);

	// If the source buffer has a shadow map (CPU-side staging buffer), flush
	// the shadow map to the staging buffer's GPU handle first via the queue,
	// then use the command encoder to copy staging→dst.  We must NOT write
	// directly to dst via wgpuQueueWriteBuffer because writeBuffer calls are
	// NOT ordered relative to draw commands within the same submission — they
	// all take effect before any draw, so every canvas in the frame would see
	// the last-written value rather than the per-canvas value.  Using the
	// encoder copy preserves the staging→dst copy order relative to draws.
	cmd->end_active_encoder();

	if (src->shadow_map) {
		// CPU-staged source: route the bytes through the scratch upload ring.
		// Every region memcpys into upload_ring_cpu at a bump offset and the
		// encoder copy reads ring→dest; the flush before submit uploads the
		// ring's used range in ONE writeBuffer. Per-region immediate writes
		// measured 60-72% of the main thread in dense fights; per-buffer
		// covering spans halved the calls but doubled the bytes — the ring
		// costs exact bytes and a single call. Queue ordering keeps the
		// upload ahead of the copies, and the cursor only resets after the
		// end-of-frame submit, so in-flight reuse cannot occur.
		const bool ring_ok = _upload_ring_ensure();
		for (uint32_t i = 0; i < p_regions.size(); i++) {
			const BufferCopyRegion &region = p_regions[i];
			uint64_t size = (region.size + 3) & ~3ULL;
			if (ring_ok && upload_ring_used + size <= upload_ring_size) {
				uint64_t r = upload_ring_used;
				memcpy(upload_ring_cpu + r, src->shadow_map + region.src_offset, size);
				upload_ring_used += size;
				wgpuCommandEncoderCopyBufferToBuffer(cmd->encoder, upload_ring, r, dst->handle, region.dst_offset, size);
			} else {
				// Ring full (or unavailable): legacy span path via the
				// source staging buffer's own GPU handle.
				_stage_pending_upload(src, region.src_offset, size);
				wgpuCommandEncoderCopyBufferToBuffer(cmd->encoder, src->handle, region.src_offset, dst->handle, region.dst_offset, size);
			}
		}
		// Staged one way or the other. Clear map_dirty so the subsequent
		// buffer_unmap() doesn't redundantly flush the entire buffer.
		src->map_dirty = false;
		return;
	}

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		const BufferCopyRegion &region = p_regions[i];
		uint64_t size = (region.size + 3) & ~3ULL;
		wgpuCommandEncoderCopyBufferToBuffer(cmd->encoder, src->handle, region.src_offset, dst->handle, region.dst_offset, size);
	}
}

void RenderingDeviceDriverWebGPU::command_copy_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<TextureCopyRegion> p_regions) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGTexture *src = (WGTexture *)(p_src_texture.id);
	WGTexture *dst = (WGTexture *)(p_dst_texture.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);

	cmd->end_active_encoder();

	// A compressed mip tail is still one physical block. WebGPU validates
	// the copy against block dimensions, not the logical 1x1/2x2 mip size.
	uint32_t block_w = 1, block_h = 1;
	if (src->rd_format != DATA_FORMAT_MAX) {
		get_compressed_image_format_block_dimensions(src->rd_format, block_w, block_h);
	} else if (dst->rd_format != DATA_FORMAT_MAX) {
		get_compressed_image_format_block_dimensions(dst->rd_format, block_w, block_h);
	}

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		const TextureCopyRegion &region = p_regions[i];

		WGPUTexelCopyTextureInfo src_copy = {};
		src_copy.texture = src->gpu_handle();
		src_copy.mipLevel = region.src_subresources.mipmap;
		// A 3D texture has no layers: its third origin coordinate is the slice,
		// as in the buffer<->texture copies.
		src_copy.origin = { (uint32_t)region.src_offset.x, (uint32_t)region.src_offset.y,
			src->dimension == WGPUTextureDimension_3D ? (uint32_t)region.src_offset.z : region.src_subresources.base_layer };
		src_copy.aspect = WGPUTextureAspect_All;

		WGPUTexelCopyTextureInfo dst_copy = {};
		dst_copy.texture = dst->gpu_handle();
		dst_copy.mipLevel = region.dst_subresources.mipmap;
		dst_copy.origin = { (uint32_t)region.dst_offset.x, (uint32_t)region.dst_offset.y,
			dst->dimension == WGPUTextureDimension_3D ? (uint32_t)region.dst_offset.z : region.dst_subresources.base_layer };
		dst_copy.aspect = WGPUTextureAspect_All;

		WGPUExtent3D extent = {
			(uint32_t(region.size.x) + block_w - 1) / block_w * block_w,
			(uint32_t(region.size.y) + block_h - 1) / block_h * block_h,
			(uint32_t)region.size.z
		};

		wgpuCommandEncoderCopyTextureToTexture(cmd->encoder, &src_copy, &dst_copy, &extent);
	}
}

static const char *_resolve_compute_wgsl_format_token(WGPUTextureFormat p_format) {
	switch (p_format) {
		case WGPUTextureFormat_R32Float:
			return "r32float";
		case WGPUTextureFormat_RG32Float:
			return "rg32float";
		case WGPUTextureFormat_RGBA16Float:
			return "rgba16float";
		case WGPUTextureFormat_RGBA32Float:
			return "rgba32float";
		default:
			return nullptr;
	}
}

// Resolve a promoted storage destination without an intermediate texture.
bool RenderingDeviceDriverWebGPU::_resolve_texture_compute(WGCommandBuffer *p_cmd, WGPUTextureFormat p_dst_format, WGPUTextureView p_src_view, WGPUTextureView p_dst_view, uint32_t p_width, uint32_t p_height) {
	const char *dst_format_token = _resolve_compute_wgsl_format_token(p_dst_format);
	if (dst_format_token == nullptr) {
		WARN_PRINT_ONCE(vformat("WebGPU: command_resolve_texture's compute-resolve fallback doesn't support destination format %d; leaving destination unresolved.", (int)p_dst_format));
		return false;
	}

	ResolveComputePipeline *rcp = resolve_compute_pipelines.getptr(p_dst_format);
	if (rcp == nullptr) {
		String wgsl = vformat(
				"@group(0) @binding(0) var src_tex: texture_multisampled_2d<f32>;\n"
				"@group(0) @binding(1) var dst_tex: texture_storage_2d<%s, write>;\n"
				"@compute @workgroup_size(8, 8, 1)\n"
				"fn main(@builtin(global_invocation_id) gid: vec3<u32>) {\n"
				"\tlet dims = textureDimensions(dst_tex);\n"
				"\tif (gid.x >= dims.x || gid.y >= dims.y) {\n"
				"\t\treturn;\n"
				"\t}\n"
				"\tlet pos = vec2<i32>(i32(gid.x), i32(gid.y));\n"
				"\tvar sum = vec4<f32>(0.0, 0.0, 0.0, 0.0);\n"
				"\tsum = sum + textureLoad(src_tex, pos, 0);\n"
				"\tsum = sum + textureLoad(src_tex, pos, 1);\n"
				"\tsum = sum + textureLoad(src_tex, pos, 2);\n"
				"\tsum = sum + textureLoad(src_tex, pos, 3);\n"
				"\ttextureStore(dst_tex, pos, sum * 0.25);\n"
				"}\n",
				dst_format_token);

		CharString wgsl_utf8 = wgsl.utf8();
		WGPUShaderSourceWGSL wgsl_source = {};
		wgsl_source.chain.sType = WGPUSType_ShaderSourceWGSL;
		wgsl_source.code = WGPUStringView{ wgsl_utf8.get_data(), WGPU_STRLEN };
		WGPUShaderModuleDescriptor mod_desc = {};
		mod_desc.nextInChain = (WGPUChainedStruct *)&wgsl_source;
		WGPUShaderModule mod = wgpuDeviceCreateShaderModule(device, &mod_desc);
		ERR_FAIL_NULL_V_MSG(mod, false, "WebGPU: failed to create compute-resolve shader module.");

		WGPUBindGroupLayoutEntry bgl_entries[2] = {};
		bgl_entries[0].binding = 0;
		bgl_entries[0].visibility = WGPUShaderStage_Compute;
		bgl_entries[0].texture.sampleType = WGPUTextureSampleType_UnfilterableFloat;
		bgl_entries[0].texture.viewDimension = WGPUTextureViewDimension_2D;
		bgl_entries[0].texture.multisampled = true;
		bgl_entries[1].binding = 1;
		bgl_entries[1].visibility = WGPUShaderStage_Compute;
		bgl_entries[1].storageTexture.access = WGPUStorageTextureAccess_WriteOnly;
		bgl_entries[1].storageTexture.format = p_dst_format;
		bgl_entries[1].storageTexture.viewDimension = WGPUTextureViewDimension_2D;

		WGPUBindGroupLayoutDescriptor bgl_desc = {};
		bgl_desc.entryCount = 2;
		bgl_desc.entries = bgl_entries;

		ResolveComputePipeline new_rcp;
		new_rcp.bind_group_layout = wgpuDeviceCreateBindGroupLayout(device, &bgl_desc);
		if (!new_rcp.bind_group_layout) {
			wgpuShaderModuleRelease(mod);
			ERR_FAIL_V_MSG(false, "WebGPU: failed to create compute-resolve bind group layout.");
		}

		WGPUPipelineLayoutDescriptor pl_desc = {};
		pl_desc.bindGroupLayoutCount = 1;
		pl_desc.bindGroupLayouts = &new_rcp.bind_group_layout;
		WGPUPipelineLayout pipeline_layout = wgpuDeviceCreatePipelineLayout(device, &pl_desc);
		if (!pipeline_layout) {
			wgpuBindGroupLayoutRelease(new_rcp.bind_group_layout);
			wgpuShaderModuleRelease(mod);
			ERR_FAIL_V_MSG(false, "WebGPU: failed to create compute-resolve pipeline layout.");
		}

		WGPUComputePipelineDescriptor cp_desc = {};
		cp_desc.layout = pipeline_layout;
		cp_desc.compute.module = mod;
		cp_desc.compute.entryPoint = WGPUStringView{ "main", WGPU_STRLEN };
		new_rcp.pipeline = wgpuDeviceCreateComputePipeline(device, &cp_desc);
		wgpuShaderModuleRelease(mod);
		wgpuPipelineLayoutRelease(pipeline_layout);
		if (!new_rcp.pipeline) {
			wgpuBindGroupLayoutRelease(new_rcp.bind_group_layout);
			ERR_FAIL_V_MSG(false, "WebGPU: failed to create compute-resolve pipeline.");
		}

		rcp = &resolve_compute_pipelines.insert(p_dst_format, new_rcp)->value;
	}

	WGPUBindGroupEntry bg_entries[2] = {};
	bg_entries[0].binding = 0;
	bg_entries[0].textureView = p_src_view;
	bg_entries[1].binding = 1;
	bg_entries[1].textureView = p_dst_view;

	WGPUBindGroupDescriptor bg_desc = {};
	bg_desc.layout = rcp->bind_group_layout;
	bg_desc.entryCount = 2;
	bg_desc.entries = bg_entries;
	WGPUBindGroup bind_group = wgpuDeviceCreateBindGroup(device, &bg_desc);
	ERR_FAIL_NULL_V_MSG(bind_group, false, "WebGPU: failed to create compute-resolve bind group.");

	WGPUComputePassDescriptor cp_pass_desc = {};
	WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(p_cmd->encoder, &cp_pass_desc);
	wgpuComputePassEncoderSetPipeline(pass, rcp->pipeline);
	wgpuComputePassEncoderSetBindGroup(pass, 0, bind_group, 0, nullptr);
	wgpuComputePassEncoderDispatchWorkgroups(pass, (p_width + 7) / 8, (p_height + 7) / 8, 1);
	wgpuComputePassEncoderEnd(pass);
	wgpuComputePassEncoderRelease(pass);
	wgpuBindGroupRelease(bind_group);
	return true;
}

void RenderingDeviceDriverWebGPU::command_resolve_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, uint32_t p_src_layer, uint32_t p_src_mipmap, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, uint32_t p_dst_layer, uint32_t p_dst_mipmap) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGTexture *src = (WGTexture *)(p_src_texture.id);
	WGTexture *dst = (WGTexture *)(p_dst_texture.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);

	// Equal formats use the native resolveTarget fast path. Storage promotion
	// can change only the destination (e.g. RG16Float velocity -> RG32Float),
	// in which case a compute pass averages directly into the promoted format.
	//
	// Without this the destination is simply never written. Anything rendering
	// through an MSAA viewport (a SubViewport with msaa_3d set — the ship preview
	// in the upgrade station) resolved into a texture that stayed black.

	// resolveTarget is colour-only; depth MSAA goes through the resolve shaders.
	ERR_FAIL_COND_MSG(_is_depth_format(src->format),
			"WebGPU: cannot resolve a depth texture through a resolve target.");
	ERR_FAIL_COND_MSG(!(src->usage & WGPUTextureUsage_RenderAttachment) ||
					!(dst->usage & WGPUTextureUsage_RenderAttachment),
			"WebGPU: cannot resolve a texture that lacks RenderAttachment usage.");

	ERR_FAIL_COND_MSG(src->sample_count != 4 || dst->sample_count != 1, "WebGPU: resolve requires 4x source and single-sample destination.");
	const bool convert_format = src->format != dst->format;
	ERR_FAIL_COND_MSG(convert_format && (!(src->usage & WGPUTextureUsage_TextureBinding) || !(dst->usage & WGPUTextureUsage_StorageBinding)),
			"WebGPU: format-converting resolve requires a sampled source and storage destination.");
	ERR_FAIL_COND(p_src_mipmap < src->base_mipmap || p_dst_mipmap < dst->base_mipmap);
	const uint32_t dst_width = MAX(1u, dst->width >> (p_dst_mipmap - dst->base_mipmap));
	const uint32_t dst_height = MAX(1u, dst->height >> (p_dst_mipmap - dst->base_mipmap));
	ERR_FAIL_COND_MSG(src->width != dst_width || src->height != dst_height, "WebGPU: resolve source and destination extents differ.");

	cmd->end_active_encoder();

	// RenderingDevice already supplies absolute layer/mip offsets, including
	// the slice base. gpu_handle() returns the parent texture; do not add twice.
	WGPUTextureViewDescriptor src_desc = {};
	src_desc.format = src->format;
	src_desc.dimension = WGPUTextureViewDimension_2D;
	src_desc.baseMipLevel = p_src_mipmap;
	src_desc.mipLevelCount = 1;
	src_desc.baseArrayLayer = p_src_layer;
	src_desc.arrayLayerCount = 1;
	src_desc.aspect = WGPUTextureAspect_All;
	WGPUTextureView src_view = wgpuTextureCreateView(src->gpu_handle(), &src_desc);

	WGPUTextureViewDescriptor dst_desc = {};
	dst_desc.format = dst->format;
	dst_desc.dimension = WGPUTextureViewDimension_2D;
	dst_desc.baseMipLevel = p_dst_mipmap;
	dst_desc.mipLevelCount = 1;
	dst_desc.baseArrayLayer = p_dst_layer;
	dst_desc.arrayLayerCount = 1;
	dst_desc.aspect = WGPUTextureAspect_All;
	WGPUTextureView dst_view = wgpuTextureCreateView(dst->gpu_handle(), &dst_desc);

	if (convert_format) {
		_resolve_texture_compute(cmd, dst->format, src_view, dst_view, dst_width, dst_height);
		wgpuTextureViewRelease(src_view);
		wgpuTextureViewRelease(dst_view);
		return;
	}

	WGPURenderPassColorAttachment color_att = {};
	color_att.view = src_view;
	color_att.resolveTarget = dst_view;
	color_att.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
	// Load, because the multisampled content to resolve is what is already there.
	// Store rather than Discard: a resolve is not the end of the source's life.
	// Forward Clustered resolves colour after the opaque pass, renders transparents
	// into the same MSAA target with loadOp=Load, then resolves again — discarding
	// here leaves that second pass loading undefined contents.
	color_att.loadOp = WGPULoadOp_Load;
	color_att.storeOp = WGPUStoreOp_Store;

	WGPURenderPassDescriptor rp_desc = {};
	rp_desc.colorAttachmentCount = 1;
	rp_desc.colorAttachments = &color_att;
	rp_desc.label = { "resolve", WGPU_STRLEN };

	WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(cmd->encoder, &rp_desc);
	wgpuRenderPassEncoderEnd(pass);
	wgpuRenderPassEncoderRelease(pass);
	wgpuTextureViewRelease(src_view);
	wgpuTextureViewRelease(dst_view);
}

// Return the byte size of a single texel for a given WGPUTextureFormat.
// Returns 0 for compressed or unknown formats.
static uint32_t _wgpu_format_byte_size(WGPUTextureFormat p_format) {
	switch (p_format) {
		case WGPUTextureFormat_R8Unorm:
		case WGPUTextureFormat_R8Snorm:
		case WGPUTextureFormat_R8Uint:
		case WGPUTextureFormat_R8Sint:
			return 1;
		case WGPUTextureFormat_R16Uint:
		case WGPUTextureFormat_R16Sint:
		case WGPUTextureFormat_R16Float:
		case WGPUTextureFormat_RG8Unorm:
		case WGPUTextureFormat_RG8Snorm:
		case WGPUTextureFormat_RG8Uint:
		case WGPUTextureFormat_RG8Sint:
			return 2;
		case WGPUTextureFormat_R32Float:
		case WGPUTextureFormat_R32Uint:
		case WGPUTextureFormat_R32Sint:
		case WGPUTextureFormat_RG16Uint:
		case WGPUTextureFormat_RG16Sint:
		case WGPUTextureFormat_RG16Float:
		case WGPUTextureFormat_RGBA8Unorm:
		case WGPUTextureFormat_RGBA8UnormSrgb:
		case WGPUTextureFormat_RGBA8Snorm:
		case WGPUTextureFormat_RGBA8Uint:
		case WGPUTextureFormat_RGBA8Sint:
		case WGPUTextureFormat_BGRA8Unorm:
		case WGPUTextureFormat_BGRA8UnormSrgb:
		case WGPUTextureFormat_RGB10A2Unorm:
		case WGPUTextureFormat_RGB10A2Uint:
		case WGPUTextureFormat_RG11B10Ufloat:
			return 4;
		case WGPUTextureFormat_RG32Float:
		case WGPUTextureFormat_RG32Uint:
		case WGPUTextureFormat_RG32Sint:
		case WGPUTextureFormat_RGBA16Uint:
		case WGPUTextureFormat_RGBA16Sint:
		case WGPUTextureFormat_RGBA16Float:
			return 8;
		case WGPUTextureFormat_RGBA32Float:
		case WGPUTextureFormat_RGBA32Uint:
		case WGPUTextureFormat_RGBA32Sint:
			return 16;
		default:
			return 0;
	}
}

// Reuse the upload/readback conversion contract for every physical texel format.
static bool _encode_clear_texel(WGPUTextureFormat p_format, const Color &p_color, uint8_t *r_texel) {
	using E = WebGPUTextureConversion::Encoding;
	WebGPUTextureConversion::Format format = _conversion_format(p_format);
	Color color = p_color;
	switch (p_format) {
		case WGPUTextureFormat_RGBA8UnormSrgb:
		case WGPUTextureFormat_BGRA8UnormSrgb:
			color = color.linear_to_srgb();
			[[fallthrough]];
		case WGPUTextureFormat_BGRA8Unorm:
			format = { E::UNORM8, 4 };
			break;
		case WGPUTextureFormat_RGB10A2Unorm:
			format = { E::RGB10A2_UNORM, 4 };
			break;
		case WGPUTextureFormat_RGB10A2Uint:
			format = { E::RGB10A2_UINT, 4 };
			break;
		case WGPUTextureFormat_RG11B10Ufloat:
			format = { E::RG11B10_UFLOAT, 3 };
			break;
		default:
			break;
	}
	if (!WebGPUTextureConversion::pixel_size(format)) {
		return false;
	}
	if (p_format == WGPUTextureFormat_BGRA8Unorm || p_format == WGPUTextureFormat_BGRA8UnormSrgb) {
		SWAP(color.r, color.b);
	}
	const double values[4] = { color.r, color.g, color.b, color.a };
	WebGPUTextureConversion::pack(r_texel, format, values);
	return true;
}

void RenderingDeviceDriverWebGPU::command_clear_color_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, const Color &p_color, const TextureSubresourceRange &p_subresources) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGTexture *tex = (WGTexture *)(p_texture.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(tex);

	cmd->end_active_encoder();

	if ((tex->usage & WGPUTextureUsage_RenderAttachment) && tex->dimension != WGPUTextureDimension_3D) {
		// Fast path: clear via a zero-draw render pass (requires RenderAttachment usage).
		for (uint32_t mip = p_subresources.base_mipmap; mip < p_subresources.base_mipmap + p_subresources.mipmap_count; mip++) {
			for (uint32_t layer = p_subresources.base_layer; layer < p_subresources.base_layer + p_subresources.layer_count; layer++) {
				WGPUTextureViewDescriptor view_desc = {};
				view_desc.format = tex->format;
				view_desc.dimension = WGPUTextureViewDimension_2D;
				view_desc.baseMipLevel = mip;
				view_desc.mipLevelCount = 1;
				view_desc.baseArrayLayer = layer;
				view_desc.arrayLayerCount = 1;
				view_desc.aspect = WGPUTextureAspect_All;

				WGPUTextureView view = wgpuTextureCreateView(tex->view_source, &view_desc);

				WGPURenderPassColorAttachment color_att = {};
				color_att.view = view;
				color_att.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
				color_att.loadOp = WGPULoadOp_Clear;
				color_att.storeOp = WGPUStoreOp_Store;
				color_att.clearValue = { p_color.r, p_color.g, p_color.b, p_color.a };

				WGPURenderPassDescriptor rp_desc = {};
				rp_desc.colorAttachmentCount = 1;
				rp_desc.colorAttachments = &color_att;

				WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(cmd->encoder, &rp_desc);
				wgpuRenderPassEncoderEnd(pass);
				wgpuRenderPassEncoderRelease(pass);
				wgpuTextureViewRelease(view);
			}
		}
	} else {
		// Queue writes run before the submitted encoder, so they cannot represent a
		// clear between dispatches. Encode copies from immutable buffer contents.
		ERR_FAIL_COND_MSG(!(tex->usage & WGPUTextureUsage_CopyDst),
				"Cannot clear texture: texture has neither RenderAttachment nor CopyDst usage.");
		const uint32_t bpp = _wgpu_format_byte_size(tex->format);
		ERR_FAIL_COND_MSG(bpp == 0, "Cannot clear texture: unsupported format.");
		const bool is_zero = p_color == Color(0, 0, 0, 0);
		uint8_t texel[16] = {};
		ERR_FAIL_COND_MSG(!is_zero && !_encode_clear_texel(tex->format, p_color, texel),
				"Cannot encode clear color for this texture format.");

		// Bound temporary allocations even for large 3D volumes. Common zero
		// clears reuse a driver-owned immutable buffer; WebGPU initializes it to
		// zero without an 8 MiB CPU upload for each SDFGI scratch volume.
		const uint64_t chunk_limit = MIN(uint64_t(4 * 1024 * 1024), device_limits.maxBufferSize) & ~uint64_t(3);
		ERR_FAIL_COND(chunk_limit < 256);
		if (is_zero && !texture_clear_zero_buffer) {
			WGPUBufferDescriptor desc = {};
			desc.size = chunk_limit;
			desc.usage = WGPUBufferUsage_CopySrc;
			texture_clear_zero_buffer = wgpuDeviceCreateBuffer(device, &desc);
			ERR_FAIL_NULL(texture_clear_zero_buffer);
		}
		const bool is_3d = tex->dimension == WGPUTextureDimension_3D;
		for (uint32_t mip = p_subresources.base_mipmap; mip < p_subresources.base_mipmap + p_subresources.mipmap_count; mip++) {
			ERR_FAIL_COND(mip < tex->base_mipmap);
			const uint32_t relative_mip = mip - tex->base_mipmap;
			const uint32_t width = MAX(1u, tex->width >> relative_mip);
			const uint32_t height = MAX(1u, tex->height >> relative_mip);
			const uint32_t depth = is_3d ? MAX(1u, tex->depth >> relative_mip) : p_subresources.layer_count;
			const uint32_t row_pitch = (width * bpp + 255u) & ~255u;
			ERR_FAIL_COND(row_pitch > chunk_limit);
			const uint32_t chunk_rows = MIN(uint64_t(height), chunk_limit / row_pitch);
			const uint32_t chunk_depth = chunk_rows == height ? MIN(uint64_t(depth), chunk_limit / (uint64_t(row_pitch) * chunk_rows)) : 1;
			const uint64_t buffer_size = uint64_t(row_pitch) * chunk_rows * chunk_depth;
			WGPUBuffer clear_buffer = texture_clear_zero_buffer;
			if (!is_zero) {
				WGPUBufferDescriptor desc = {};
				desc.size = buffer_size;
				desc.usage = WGPUBufferUsage_CopySrc;
				desc.mappedAtCreation = true;
				clear_buffer = wgpuDeviceCreateBuffer(device, &desc);
				ERR_FAIL_NULL(clear_buffer);
				uint8_t *data = static_cast<uint8_t *>(wgpuBufferGetMappedRange(clear_buffer, 0, buffer_size));
				if (!data) {
					wgpuBufferRelease(clear_buffer);
					ERR_FAIL_MSG("Cannot map texture clear upload buffer.");
				}
				// The aligned row padding is not copied into the texture.
				for (uint64_t row = 0; row < uint64_t(chunk_rows) * chunk_depth; row++) {
					for (uint32_t x = 0; x < width; x++) {
						memcpy(data + row * row_pitch + x * bpp, texel, bpp);
					}
				}
				wgpuBufferUnmap(clear_buffer);
			}
			for (uint32_t z = 0; z < depth; z += chunk_depth) {
				for (uint32_t y = 0; y < height; y += chunk_rows) {
					WGPUTexelCopyBufferInfo src = {};
					src.buffer = clear_buffer;
					src.layout.bytesPerRow = row_pitch;
					src.layout.rowsPerImage = chunk_rows;
					WGPUTexelCopyTextureInfo dst = {};
					dst.texture = tex->gpu_handle();
					dst.mipLevel = mip;
					dst.origin = { 0, y, is_3d ? z : p_subresources.base_layer + z };
					dst.aspect = WGPUTextureAspect_All;
					WGPUExtent3D extent = { width, MIN(chunk_rows, height - y), MIN(chunk_depth, depth - z) };
					wgpuCommandEncoderCopyBufferToTexture(cmd->encoder, &src, &dst, &extent);
				}
			}
			if (!is_zero) {
				// Encoding retains the buffer. Destroying before submission would
				// invalidate the command; release our reference instead.
				wgpuBufferRelease(clear_buffer);
			}
		}
	}
}

void RenderingDeviceDriverWebGPU::command_clear_depth_stencil_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, float p_depth, uint8_t p_stencil, const TextureSubresourceRange &p_subresources) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGTexture *tex = (WGTexture *)(p_texture.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(tex);

	cmd->end_active_encoder();

	bool has_depth = is_depth_format_wgpu(tex->format);
	bool has_stencil = has_stencil_wgpu(tex->format);

	for (uint32_t mip = p_subresources.base_mipmap; mip < p_subresources.base_mipmap + p_subresources.mipmap_count; mip++) {
		for (uint32_t layer = p_subresources.base_layer; layer < p_subresources.base_layer + p_subresources.layer_count; layer++) {
			WGPUTextureViewDescriptor view_desc = {};
			view_desc.format = tex->format;
			view_desc.dimension = WGPUTextureViewDimension_2D;
			view_desc.baseMipLevel = mip;
			view_desc.mipLevelCount = 1;
			view_desc.baseArrayLayer = layer;
			view_desc.arrayLayerCount = 1;
			view_desc.aspect = WGPUTextureAspect_All;

			WGPUTextureView view = wgpuTextureCreateView(tex->view_source, &view_desc);

			WGPURenderPassDepthStencilAttachment ds_att = {};
			ds_att.view = view;
			if (has_depth) {
				ds_att.depthLoadOp = WGPULoadOp_Clear;
				ds_att.depthStoreOp = WGPUStoreOp_Store;
				ds_att.depthClearValue = p_depth;
			} else {
				ds_att.depthLoadOp = WGPULoadOp_Undefined;
				ds_att.depthStoreOp = WGPUStoreOp_Undefined;
				ds_att.depthReadOnly = true;
			}
			if (has_stencil) {
				ds_att.stencilLoadOp = WGPULoadOp_Clear;
				ds_att.stencilStoreOp = WGPUStoreOp_Store;
				ds_att.stencilClearValue = p_stencil;
			} else {
				ds_att.stencilLoadOp = WGPULoadOp_Undefined;
				ds_att.stencilStoreOp = WGPUStoreOp_Undefined;
				ds_att.stencilReadOnly = true;
			}

			WGPURenderPassDescriptor rp_desc = {};
			rp_desc.depthStencilAttachment = &ds_att;

			WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(cmd->encoder, &rp_desc);
			wgpuRenderPassEncoderEnd(pass);
			wgpuRenderPassEncoderRelease(pass);
			wgpuTextureViewRelease(view);
		}
	}
}

void RenderingDeviceDriverWebGPU::command_copy_buffer_to_texture(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<BufferTextureCopyRegion> p_regions) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGBuffer *src = (WGBuffer *)(p_src_buffer.id);
	WGTexture *dst = (WGTexture *)(p_dst_texture.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);

	cmd->end_active_encoder();

	// Compressed formats must pass a block-aligned copy extent. For mip levels
	// smaller than the block size (e.g. a 2x2 mip of a BC3 texture), the physical
	// size is the next block multiple, and WebGPU rejects non-multiple extents.
	uint32_t block_w = 1, block_h = 1;
	if (dst->rd_format != DATA_FORMAT_MAX) {
		get_compressed_image_format_block_dimensions(dst->rd_format, block_w, block_h);
	}

	// When the source buffer has a CPU shadow_map (WebGPU staging buffers),
	// use wgpuQueueWriteTexture to upload data directly from CPU memory
	// to the GPU texture. This bypasses the GPU staging buffer entirely,
	// avoiding the need to flush shadow_map → GPU buffer first.
	const bool use_write_texture = (src->shadow_map != nullptr);

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		const BufferTextureCopyRegion &region = p_regions[i];

		uint32_t copy_w = (uint32_t)region.texture_region_size.x;
		uint32_t copy_h = (uint32_t)region.texture_region_size.y;
		if (block_w > 1 || block_h > 1) {
			copy_w = ((copy_w + block_w - 1) / block_w) * block_w;
			copy_h = ((copy_h + block_h - 1) / block_h) * block_h;
		}

		WGPUTexelCopyTextureInfo dst_copy = {};
		dst_copy.texture = dst->gpu_handle();
		dst_copy.mipLevel = region.texture_subresource.mipmap;
		dst_copy.origin = { (uint32_t)region.texture_offset.x, (uint32_t)region.texture_offset.y,
			dst->dimension == WGPUTextureDimension_3D ? (uint32_t)region.texture_offset.z : region.texture_subresource.layer };
		dst_copy.aspect = WGPUTextureAspect_All;

		WGPUExtent3D extent = { copy_w, copy_h, (uint32_t)region.texture_region_size.z };

		uint32_t aligned_bpr = ((region.row_pitch + 255) / 256) * 256; // 256-byte aligned.
		uint32_t rows_per_image = (block_h > 1) ? (copy_h / block_h) : copy_h;

		if (use_write_texture) {
			// Direct CPU→GPU upload via queue.writeTexture — no GPU staging buffer needed.
			WGPUTexelCopyBufferLayout layout = {};
			layout.offset = 0; // Data pointer already points to the right offset.
			layout.bytesPerRow = aligned_bpr;
			layout.rowsPerImage = rows_per_image;

			const uint8_t *data_ptr = src->shadow_map + region.buffer_offset;
			uint64_t data_size = (uint64_t)aligned_bpr * rows_per_image;

			wgpuQueueWriteTexture(queue, &dst_copy, data_ptr, data_size, &layout, &extent);
		} else {
			// Standard path: copy from GPU buffer to texture.
			WGPUTexelCopyBufferInfo src_info = {};
			src_info.buffer = src->handle;
			src_info.layout.offset = region.buffer_offset;
			src_info.layout.bytesPerRow = aligned_bpr;
			src_info.layout.rowsPerImage = rows_per_image;

			wgpuCommandEncoderCopyBufferToTexture(cmd->encoder, &src_info, &dst_copy, &extent);
		}
	}

	// When we used the writeTexture path, data went directly from the shadow_map
	// to the GPU texture — the staging buffer's GPU-side copy was never involved.
	// Clear map_dirty so the subsequent buffer_unmap() is a no-op instead of
	// redundantly flushing the entire staging buffer (often 32MB) to the GPU.
	if (use_write_texture) {
		src->map_dirty = false;
	}

	// Read/write snapshots are refreshed by the command encoder immediately
	// before dispatch. Replaying CPU uploads to every shadow here duplicates
	// transfers and misses GPU-written data, new variants and shared slices.
}

// Single-call multi-layer buffer→texture upload. The WGSL queue.writeTexture
// API supports `extent.depthOrArrayLayers > 1` for 2D-array textures, with
// consecutive layers laid out at `rowsPerImage * bytesPerRow` byte stride
// in the source buffer. The engine packs all N layers contiguously in the
// staging buffer, so we issue a single wgpuQueueWriteTexture covering
// [layer .. layer+N) instead of looping. Each wgpuQueueWriteTexture call
// crosses wasm→JS→WebGPU and incurs ~9-11 ms fixed overhead, so this saves
// (N-1) × ~10 ms during initial Texture2DArray uploads.
void RenderingDeviceDriverWebGPU::command_copy_buffer_to_texture_layered(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, const BufferTextureCopyRegion &p_base_region, uint32_t p_layer_count, uint64_t p_per_layer_byte_stride) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGBuffer *src = (WGBuffer *)(p_src_buffer.id);
	WGTexture *dst = (WGTexture *)(p_dst_texture.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);

	if (p_layer_count == 0) {
		return;
	}

	cmd->end_active_encoder();

	// Block-aligned copy extent (matches command_copy_buffer_to_texture).
	uint32_t block_w = 1, block_h = 1;
	if (dst->rd_format != DATA_FORMAT_MAX) {
		get_compressed_image_format_block_dimensions(dst->rd_format, block_w, block_h);
	}

	uint32_t copy_w = (uint32_t)p_base_region.texture_region_size.x;
	uint32_t copy_h = (uint32_t)p_base_region.texture_region_size.y;
	if (block_w > 1 || block_h > 1) {
		copy_w = ((copy_w + block_w - 1) / block_w) * block_w;
		copy_h = ((copy_h + block_h - 1) / block_h) * block_h;
	}

	WGPUTexelCopyTextureInfo dst_copy = {};
	dst_copy.texture = dst->gpu_handle();
	dst_copy.mipLevel = p_base_region.texture_subresource.mipmap;
	// .origin.z is the starting array layer; extent.depthOrArrayLayers covers N.
	dst_copy.origin = { (uint32_t)p_base_region.texture_offset.x, (uint32_t)p_base_region.texture_offset.y, p_base_region.texture_subresource.layer };
	dst_copy.aspect = WGPUTextureAspect_All;

	WGPUExtent3D extent = { copy_w, copy_h, p_layer_count };

	uint32_t aligned_bpr = ((p_base_region.row_pitch + 255) / 256) * 256; // 256-byte aligned per WebGPU spec.
	uint32_t rows_per_image = (block_h > 1) ? (copy_h / block_h) : copy_h;

	// Sanity check: layer stride must match aligned_bpr * rows_per_image, else
	// consecutive layers in staging won't be at the offsets WebGPU expects.
	// _texture_initialize_layered packs with this exact stride.
	const uint64_t expected_stride = (uint64_t)aligned_bpr * rows_per_image;
	if (p_per_layer_byte_stride != expected_stride) {
		// Fall back to the per-layer default behavior — preserves correctness
		// at the cost of the optimization. Should not happen with our caller.
		for (uint32_t i = 0; i < p_layer_count; i++) {
			BufferTextureCopyRegion r = p_base_region;
			r.texture_subresource.layer += i;
			r.buffer_offset += i * p_per_layer_byte_stride;
			command_copy_buffer_to_texture(p_cmd_buffer, p_src_buffer, p_dst_texture, p_dst_texture_layout, r);
		}
		return;
	}

	const bool use_write_texture = (src->shadow_map != nullptr);

	if (use_write_texture) {
		// Direct CPU→GPU upload via queue.writeTexture covering all N layers.
		WGPUTexelCopyBufferLayout layout = {};
		layout.offset = 0;
		layout.bytesPerRow = aligned_bpr;
		layout.rowsPerImage = rows_per_image;

		const uint8_t *data_ptr = src->shadow_map + p_base_region.buffer_offset;
		uint64_t data_size = expected_stride * (uint64_t)p_layer_count;

		wgpuQueueWriteTexture(queue, &dst_copy, data_ptr, data_size, &layout, &extent);

		// Data went directly from shadow_map → GPU texture. Clear map_dirty so
		// buffer_unmap() doesn't redundantly flush the entire staging buffer.
		src->map_dirty = false;
	} else {
		// Standard path: GPU buffer → texture, single command covering N layers.
		WGPUTexelCopyBufferInfo src_info = {};
		src_info.buffer = src->handle;
		src_info.layout.offset = p_base_region.buffer_offset;
		src_info.layout.bytesPerRow = aligned_bpr;
		src_info.layout.rowsPerImage = rows_per_image;

		wgpuCommandEncoderCopyBufferToTexture(cmd->encoder, &src_info, &dst_copy, &extent);
	}
}

// Direct CPU->GPU texture write for one or more layers. Mirrors the writeTexture
// branch of command_copy_buffer_to_texture_layered, but takes a CPU pointer
// directly instead of going through a transfer worker's GPU staging buffer +
// shadow_map.
//
// Save vs transfer-worker path on tier 1024 (75 layers, 300 MB total):
//   - 1x wgpuDeviceCreateBuffer(300 MB) eliminated (peak VRAM -300 MB)
//   - 1x command encoder begin/end eliminated
//   - 1x pipeline-barrier no-op eliminated
//   - The single multi-layer wgpuQueueWriteTexture is the same as before.
void RenderingDeviceDriverWebGPU::texture_initialize_direct_layered(TextureID p_dst_texture, TextureLayout p_dst_layout, const uint8_t *p_cpu_data, uint64_t p_total_size, uint32_t p_aligned_bpr, uint32_t p_rows_per_image, uint32_t p_width, uint32_t p_height, uint32_t p_layer_count, uint32_t p_base_layer, uint32_t p_mip_level) {
	WGTexture *dst = (WGTexture *)(p_dst_texture.id);
	ERR_FAIL_NULL(dst);
	ERR_FAIL_NULL(p_cpu_data);
	if (p_layer_count == 0 || p_total_size == 0) {
		return;
	}

	// Block-aligned copy extent (matches command_copy_buffer_to_texture).
	uint32_t block_w = 1, block_h = 1;
	if (dst->rd_format != DATA_FORMAT_MAX) {
		get_compressed_image_format_block_dimensions(dst->rd_format, block_w, block_h);
	}
	uint32_t copy_w = p_width;
	uint32_t copy_h = p_height;
	if (block_w > 1 || block_h > 1) {
		copy_w = ((copy_w + block_w - 1) / block_w) * block_w;
		copy_h = ((copy_h + block_h - 1) / block_h) * block_h;
	}

	WGPUTexelCopyTextureInfo dst_copy = {};
	dst_copy.texture = dst->gpu_handle();
	dst_copy.mipLevel = p_mip_level;
	dst_copy.origin = { 0, 0, p_base_layer };
	dst_copy.aspect = WGPUTextureAspect_All;

	WGPUExtent3D extent = { copy_w, copy_h, p_layer_count };

	WGPUTexelCopyBufferLayout layout = {};
	layout.offset = 0;
	layout.bytesPerRow = p_aligned_bpr;
	layout.rowsPerImage = p_rows_per_image;

	wgpuQueueWriteTexture(queue, &dst_copy, p_cpu_data, p_total_size, &layout, &extent);
}

void RenderingDeviceDriverWebGPU::command_copy_texture_to_buffer(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, BufferID p_dst_buffer, VectorView<BufferTextureCopyRegion> p_regions) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGTexture *src = (WGTexture *)(p_src_texture.id);
	WGBuffer *dst = (WGBuffer *)(p_dst_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(src);
	ERR_FAIL_NULL(dst);

	cmd->end_active_encoder();

	// Block-alignment: see command_copy_buffer_to_texture for the rationale.
	uint32_t block_w = 1, block_h = 1;
	if (src->rd_format != DATA_FORMAT_MAX) {
		get_compressed_image_format_block_dimensions(src->rd_format, block_w, block_h);
	}

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		const BufferTextureCopyRegion &region = p_regions[i];

		uint32_t copy_w = (uint32_t)region.texture_region_size.x;
		uint32_t copy_h = (uint32_t)region.texture_region_size.y;
		if (block_w > 1 || block_h > 1) {
			copy_w = ((copy_w + block_w - 1) / block_w) * block_w;
			copy_h = ((copy_h + block_h - 1) / block_h) * block_h;
		}

		WGPUTexelCopyTextureInfo src_copy = {};
		src_copy.texture = src->gpu_handle();
		src_copy.mipLevel = region.texture_subresource.mipmap;
		src_copy.origin = { (uint32_t)region.texture_offset.x, (uint32_t)region.texture_offset.y,
			src->dimension == WGPUTextureDimension_3D ? (uint32_t)region.texture_offset.z : region.texture_subresource.layer };
		src_copy.aspect = WGPUTextureAspect_All;

		// RD sized and aligned the staging row for the physical GPU format.
		// Preserve that pitch: compressed formats have bytes per block, not a
		// per-texel byte size, so width * wgpu_format_pixel_size() gives zero.
		WGPUTexelCopyBufferInfo dst_info = {};
		dst_info.buffer = dst->handle;
		dst_info.layout.offset = region.buffer_offset;
		dst_info.layout.bytesPerRow = ((region.row_pitch + 255) / 256) * 256;
		dst_info.layout.rowsPerImage = (block_h > 1) ? (copy_h / block_h) : copy_h;

		WGPUExtent3D extent = { copy_w, copy_h, (uint32_t)region.texture_region_size.z };

		wgpuCommandEncoderCopyTextureToBuffer(cmd->encoder, &src_copy, &dst_info, &extent);
	}
}

// =============================================================================
// PIPELINE
// =============================================================================

void RenderingDeviceDriverWebGPU::pipeline_free(PipelineID p_pipeline) {
	WGPipelineWrapper *pw = (WGPipelineWrapper *)(p_pipeline.id);
	ERR_FAIL_NULL(pw);
	{
		MutexLock lock(pw->mutex);
		if (pw->pending_creations > 0) {
			// An asynchronous creation is still in flight and the Dawn callback holds
			// this pointer — hand destruction over to the last callback.
			pw->orphaned = true;
			return;
		}
	}
	_pipeline_wrapper_destroy(pw);
}

void RenderingDeviceDriverWebGPU::command_bind_push_constants(CommandBufferID p_cmd_buffer, ShaderID p_shader, uint32_t p_first_index, VectorView<uint32_t> p_data) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);

	uint32_t offset = p_first_index * sizeof(uint32_t);
	uint32_t size = p_data.size() * sizeof(uint32_t);
	ERR_FAIL_COND(offset + size > WGCommandBuffer::MAX_PUSH_CONSTANT_SIZE);

	memcpy(cmd->push_constant_data + offset, &p_data[0], size);
	cmd->push_constant_data_len = MAX(cmd->push_constant_data_len, offset + size);
	cmd->push_constants_dirty = true;
}

void RenderingDeviceDriverWebGPU::_ensure_push_constant_space(WGCommandBuffer *p_cmd_buf, uint32_t p_aligned_size) {
	if (push_constant_ring_offset + p_aligned_size > PUSH_CONSTANT_RING_SIZE) {
		// Ring overflow: flush + submit to freeze all prior dispatches/draws' data, then reset.
		// This guarantees earlier work in the submitted command buffer sees correct push
		// constant values (wgpuQueueWriteBuffer is ordered-before submit).
		perf.ring_overflows++;

		// Remember which encoder type was active so we can restart the correct one.
		const bool was_render = (p_cmd_buf->render_encoder != nullptr);
		const bool was_compute = (p_cmd_buf->compute_encoder != nullptr);

		// 1. Flush any dirty shadow data.
		if (push_constant_shadow_dirty_start < push_constant_shadow_dirty_end) {
			wgpuQueueWriteBuffer(queue, push_constant_ring_buffer, push_constant_shadow_dirty_start,
					push_constant_shadow + push_constant_shadow_dirty_start,
					push_constant_shadow_dirty_end - push_constant_shadow_dirty_start);
			push_constant_shadow_dirty_start = UINT32_MAX;
			push_constant_shadow_dirty_end = 0;
		}

		// 2. End current pass (render or compute) before finishing encoder.
		if (p_cmd_buf->render_encoder) {
			wgpuRenderPassEncoderEnd(p_cmd_buf->render_encoder);
			wgpuRenderPassEncoderRelease(p_cmd_buf->render_encoder);
			p_cmd_buf->render_encoder = nullptr;
		}
		if (p_cmd_buf->compute_encoder) {
			wgpuComputePassEncoderEnd(p_cmd_buf->compute_encoder);
			wgpuComputePassEncoderRelease(p_cmd_buf->compute_encoder);
			p_cmd_buf->compute_encoder = nullptr;
		}

		// 3. Finish + submit the current command buffer (non-blocking).
		if (p_cmd_buf->encoder) {
			// The buffer may carry encoder copies whose staging spans are
			// still pending — they must land before this early submit.
			_flush_pending_staging_uploads();
			WGPUCommandBuffer finished = wgpuCommandEncoderFinish(p_cmd_buf->encoder, nullptr);
			if (finished) {
				wgpuQueueSubmit(queue, 1, &finished);
				wgpuCommandBufferRelease(finished);
			}
			wgpuCommandEncoderRelease(p_cmd_buf->encoder);
			p_cmd_buf->encoder = nullptr;
		}

		// 4. Reset ring offset — submitted data is frozen by queue ordering.
		push_constant_ring_offset = 0;

		// 5. Create fresh encoder.
		p_cmd_buf->encoder = wgpuDeviceCreateCommandEncoder(device, nullptr);

		if (was_compute) {
			// 6a. Restart compute pass and rebind state.
			WGPUComputePassDescriptor cp_desc = {};
			p_cmd_buf->compute_encoder = wgpuCommandEncoderBeginComputePass(p_cmd_buf->encoder, &cp_desc);
			p_cmd_buf->active_encoder = WGCommandBuffer::COMPUTE;

			// Rebind compute pipeline.
			WGPipelineWrapper *pw = p_cmd_buf->render_state.current_pipeline;
			if (pw) {
				wgpuComputePassEncoderSetPipeline(p_cmd_buf->compute_encoder, pw->compute_handle);
				if (pw->shader) {
					for (uint32_t gap_idx : pw->shader->gap_bind_group_indices) {
						wgpuComputePassEncoderSetBindGroup(p_cmd_buf->compute_encoder, gap_idx, empty_bind_group, 0, nullptr);
					}
				}
			}

			// Rebind all bind groups from saved state.
			for (uint32_t i = 0; i < WGCommandBuffer::MAX_BIND_GROUPS; i++) {
				const auto &bs = p_cmd_buf->last_bound_state[i];
				if (bs.group) {
					wgpuComputePassEncoderSetBindGroup(p_cmd_buf->compute_encoder, i, bs.group, bs.dynamic_offset_count, bs.dynamic_offsets);
				}
			}

			// Invalidate redundancy caches.
			for (uint32_t i = 0; i < WGCommandBuffer::MAX_BIND_GROUPS; i++) {
				p_cmd_buf->bound_bind_groups[i] = nullptr;
			}
		} else if (was_render) {
			// 6b. Restart render pass with LoadOp::Load to preserve framebuffer content.
			WGRenderPass *rp = p_cmd_buf->render_state.render_pass;
			WGFramebuffer *fb = p_cmd_buf->render_state.framebuffer;
			if (rp && fb) {
				const WGRenderPass::SubpassInfo &subpass = rp->subpasses[p_cmd_buf->render_state.current_subpass];

				LocalVector<WGPURenderPassColorAttachment> color_attachments;
				for (uint32_t i = 0; i < subpass.color_references.size(); i++) {
					const RDD::AttachmentReference &ref = subpass.color_references[i];
					WGPURenderPassColorAttachment att = {};
					att.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;

					if (ref.attachment == RDD::AttachmentReference::UNUSED) {
						att.view = nullptr;
						att.loadOp = WGPULoadOp_Load;
						att.storeOp = WGPUStoreOp_Discard;
						color_attachments.push_back(att);
						continue;
					}

					if (ref.attachment < fb->attachment_views.size()) {
						att.view = fb->attachment_views[ref.attachment];
					}
					if (i < subpass.resolve_references.size()) {
						const RDD::AttachmentReference &res_ref = subpass.resolve_references[i];
						if (res_ref.attachment != RDD::AttachmentReference::UNUSED &&
								res_ref.attachment < fb->attachment_views.size()) {
							att.resolveTarget = fb->attachment_views[res_ref.attachment];
						}
					}
					att.loadOp = WGPULoadOp_Load;
					att.storeOp = WGPUStoreOp_Store;
					color_attachments.push_back(att);
				}

				WGPURenderPassDepthStencilAttachment ds_att = {};
				WGPURenderPassDepthStencilAttachment *ds_att_ptr = nullptr;
				const RDD::AttachmentReference &ds_ref = subpass.depth_stencil_reference;
				if (ds_ref.attachment != RDD::AttachmentReference::UNUSED &&
						ds_ref.attachment < fb->attachment_views.size()) {
					ds_att.view = fb->attachment_views[ds_ref.attachment];
					if (ds_ref.attachment < rp->attachments.size()) {
						WGPUTextureFormat wgpu_fmt = _data_format_to_wgpu(rp->attachments[ds_ref.attachment].format);
						bool has_depth = is_depth_format_wgpu(wgpu_fmt);
						bool has_stencil = has_stencil_wgpu(wgpu_fmt);
						if (has_depth) {
							ds_att.depthLoadOp = WGPULoadOp_Load;
							ds_att.depthStoreOp = WGPUStoreOp_Store;
						} else {
							ds_att.depthLoadOp = WGPULoadOp_Undefined;
							ds_att.depthStoreOp = WGPUStoreOp_Undefined;
							ds_att.depthReadOnly = true;
						}
						if (has_stencil) {
							ds_att.stencilLoadOp = WGPULoadOp_Load;
							ds_att.stencilStoreOp = WGPUStoreOp_Store;
						} else {
							ds_att.stencilLoadOp = WGPULoadOp_Undefined;
							ds_att.stencilStoreOp = WGPUStoreOp_Undefined;
							ds_att.stencilReadOnly = true;
						}
					} else {
						ds_att.depthLoadOp = WGPULoadOp_Load;
						ds_att.depthStoreOp = WGPUStoreOp_Store;
						ds_att.depthClearValue = 1.0f;
						ds_att.stencilLoadOp = WGPULoadOp_Load;
						ds_att.stencilStoreOp = WGPUStoreOp_Store;
					}
					ds_att_ptr = &ds_att;
				}

				WGPURenderPassDescriptor pass_desc = {};
				if (color_attachments.is_empty() && ds_att_ptr == nullptr) {
					WGPUTextureView dummy_view = _get_dummy_attachment_view(
							p_cmd_buf->render_state.render_area_width,
							p_cmd_buf->render_state.render_area_height);
					if (dummy_view != nullptr) {
						WGPURenderPassColorAttachment dummy = {};
						dummy.view = dummy_view;
						dummy.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
						dummy.loadOp = WGPULoadOp_Clear;
						dummy.storeOp = WGPUStoreOp_Discard;
						color_attachments.push_back(dummy);
					}
				}
				pass_desc.colorAttachmentCount = color_attachments.size();
				pass_desc.colorAttachments = color_attachments.ptr();
				pass_desc.depthStencilAttachment = ds_att_ptr;

				p_cmd_buf->render_encoder = wgpuCommandEncoderBeginRenderPass(p_cmd_buf->encoder, &pass_desc);
				p_cmd_buf->active_encoder = WGCommandBuffer::RENDER;

				p_cmd_buf->render_state.replay_dynamic_state(p_cmd_buf->render_encoder);

				// Rebind render pipeline.
				WGPipelineWrapper *pw = p_cmd_buf->render_state.current_pipeline;
				if (pw) {
					wgpuRenderPassEncoderSetPipeline(p_cmd_buf->render_encoder, pw->render_handle);
					wgpuRenderPassEncoderSetStencilReference(p_cmd_buf->render_encoder, pw->stencil_reference);
					if (pw->shader) {
						for (uint32_t gap_idx : pw->shader->gap_bind_group_indices) {
							wgpuRenderPassEncoderSetBindGroup(p_cmd_buf->render_encoder, gap_idx, empty_bind_group, 0, nullptr);
						}
					}
				}

				// Rebind all bind groups from saved state.
				for (uint32_t i = 0; i < WGCommandBuffer::MAX_BIND_GROUPS; i++) {
					const auto &bs = p_cmd_buf->last_bound_state[i];
					if (bs.group) {
						wgpuRenderPassEncoderSetBindGroup(p_cmd_buf->render_encoder, i, bs.group, bs.dynamic_offset_count, bs.dynamic_offsets);
					}
				}

				// Rebind vertex buffers.
				for (uint32_t i = 0; i < WGCommandBuffer::RenderState::MAX_VERTEX_BINDINGS; i++) {
					if (p_cmd_buf->render_state.current_vertex_buffers[i]) {
						wgpuRenderPassEncoderSetVertexBuffer(p_cmd_buf->render_encoder, i,
								p_cmd_buf->render_state.current_vertex_buffers[i],
								p_cmd_buf->render_state.current_vertex_offsets[i], WGPU_WHOLE_SIZE);
					}
				}

				// Rebind index buffer.
				if (p_cmd_buf->render_state.current_index_buffer) {
					wgpuRenderPassEncoderSetIndexBuffer(p_cmd_buf->render_encoder,
							p_cmd_buf->render_state.current_index_buffer,
							p_cmd_buf->render_state.current_index_format,
							p_cmd_buf->render_state.current_index_offset, WGPU_WHOLE_SIZE);
				}

				// Invalidate redundancy caches (state was just rebound fresh).
				for (uint32_t i = 0; i < WGCommandBuffer::MAX_BIND_GROUPS; i++) {
					p_cmd_buf->bound_bind_groups[i] = nullptr;
				}
			}
		}
	}
}

void RenderingDeviceDriverWebGPU::_flush_push_constants(WGCommandBuffer *p_cmd_buf, WGShader *p_shader) {
	if (!p_cmd_buf->push_constants_dirty || p_cmd_buf->push_constant_data_len == 0 || !p_shader) {
		perf.push_constant_skipped++;
		return;
	}
	if (p_shader->push_constant_bind_group == UINT32_MAX || !push_constant_bind_group) {
		p_cmd_buf->push_constants_dirty = false;
		perf.push_constant_skipped++;
		return; // Shader has no push constants.
	}

	perf.push_constant_writes++;

	// Write push constant data to CPU shadow buffer (batched GPU write at submit time).
	uint32_t aligned_size = (p_cmd_buf->push_constant_data_len + PUSH_CONSTANT_SLOT_ALIGNMENT - 1) & ~(PUSH_CONSTANT_SLOT_ALIGNMENT - 1);

	if (push_constant_ring_offset + aligned_size > PUSH_CONSTANT_RING_SIZE) {
		_ensure_push_constant_space(p_cmd_buf, aligned_size);
	}

	memcpy(push_constant_shadow + push_constant_ring_offset, p_cmd_buf->push_constant_data, p_cmd_buf->push_constant_data_len);

	// Track dirty range for batched flush.
	if (push_constant_ring_offset < push_constant_shadow_dirty_start) {
		push_constant_shadow_dirty_start = push_constant_ring_offset;
	}
	uint32_t end = push_constant_ring_offset + aligned_size;
	if (end > push_constant_shadow_dirty_end) {
		push_constant_shadow_dirty_end = end;
	}

	uint32_t dynamic_offset = push_constant_ring_offset;

	// Choose which bind group to rebind at the PC group:
	// - If the shader has a merged layout (material + PC) AND the material uniform set
	//   was previously bound, use that combined bind group.
	// - Otherwise, fall back to the universal PC-only bind group.
	WGPUBindGroup pc_bind_group_to_use;
	bool use_merged = (p_shader->merged_pc_group_layout && p_cmd_buf->current_pc_bind_group != nullptr);
	if (use_merged) {
		pc_bind_group_to_use = p_cmd_buf->current_pc_bind_group;
	} else {
		pc_bind_group_to_use = push_constant_bind_group;
	}

	// Task 7.5: If the merged PC group also contains material dynamic-offset UBOs,
	// we need to preserve those offsets while patching in the new PC ring offset.
	// command_bind_*_uniform_sets saved the material offsets in
	// pc_group_material_dyn_offsets[] in binding order; the PC ring's own dynamic
	// offset is appended last (the PC ring binding is always the highest binding
	// in the merged group — see rendering_shader_container_webgpu.cpp).
	uint32_t dyn_offsets[WGCommandBuffer::MAX_PC_GROUP_MATERIAL_DYN + 1];
	uint32_t num_dyn_offsets;
	if (use_merged && p_cmd_buf->pc_group_material_dyn_count > 0) {
		uint32_t mat_count = p_cmd_buf->pc_group_material_dyn_count;
		if (mat_count > WGCommandBuffer::MAX_PC_GROUP_MATERIAL_DYN) {
			mat_count = WGCommandBuffer::MAX_PC_GROUP_MATERIAL_DYN;
		}
		for (uint32_t j = 0; j < mat_count; j++) {
			dyn_offsets[j] = p_cmd_buf->pc_group_material_dyn_offsets[j];
		}
		dyn_offsets[mat_count] = dynamic_offset;
		num_dyn_offsets = mat_count + 1;
	} else {
		dyn_offsets[0] = dynamic_offset;
		num_dyn_offsets = 1;
	}

	// Bind the push constant ring buffer bind group with the assembled dynamic offsets.
	if (p_cmd_buf->render_encoder) {
		wgpuRenderPassEncoderSetBindGroup(p_cmd_buf->render_encoder, p_shader->push_constant_bind_group, pc_bind_group_to_use, num_dyn_offsets, dyn_offsets);
	} else if (p_cmd_buf->compute_encoder) {
		wgpuComputePassEncoderSetBindGroup(p_cmd_buf->compute_encoder, p_shader->push_constant_bind_group, pc_bind_group_to_use, num_dyn_offsets, dyn_offsets);
	}

	// A storage snapshot or ring overflow can restart the pass without new
	// push constants. Preserve the actual ring offset, not the placeholder
	// saved when the material set was originally bound.
	if (p_shader->push_constant_bind_group < WGCommandBuffer::MAX_BIND_GROUPS) {
		auto &state = p_cmd_buf->last_bound_state[p_shader->push_constant_bind_group];
		state.group = pc_bind_group_to_use;
		state.dynamic_offset_count = num_dyn_offsets;
		for (uint32_t i = 0; i < num_dyn_offsets; i++) {
			state.dynamic_offsets[i] = dyn_offsets[i];
		}
	}

	p_cmd_buf->last_flushed_pc_offset = push_constant_ring_offset;
	push_constant_ring_offset += aligned_size;
	p_cmd_buf->push_constants_dirty = false;
}

bool RenderingDeviceDriverWebGPU::pipeline_cache_create(const Vector<uint8_t> &p_data) {
	return true; // No-op.
}

void RenderingDeviceDriverWebGPU::pipeline_cache_free() {
	// No-op.
}

size_t RenderingDeviceDriverWebGPU::pipeline_cache_query_size() {
	// We don't implement a pipeline cache, but must return non-zero so
	// RenderingDevice::update_pipeline_cache() doesn't emit an error every frame.
	return 1;
}

Vector<uint8_t> RenderingDeviceDriverWebGPU::pipeline_cache_serialize() {
	return Vector<uint8_t>();
}

// =============================================================================
// RENDERING
// =============================================================================

RDD::RenderPassID RenderingDeviceDriverWebGPU::render_pass_create(VectorView<Attachment> p_attachments, VectorView<Subpass> p_subpasses, VectorView<SubpassDependency> p_subpass_dependencies, uint32_t p_view_count, AttachmentReference p_fragment_density_map_attachment) {
	WGRenderPass *rp = new WGRenderPass();
	rp->view_count = p_view_count;

	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		rp->attachments.push_back(p_attachments[i]);
	}

	for (uint32_t i = 0; i < p_subpasses.size(); i++) {
		WGRenderPass::SubpassInfo sp;
		sp.color_references = p_subpasses[i].color_references;
		sp.input_references = p_subpasses[i].input_references;
		sp.depth_stencil_reference = p_subpasses[i].depth_stencil_reference;
		sp.resolve_references = p_subpasses[i].resolve_references;
		rp->subpasses.push_back(sp);
	}

	return RenderPassID(rp);
}

WGPUTextureView RenderingDeviceDriverWebGPU::_get_dummy_attachment_view(uint32_t p_width, uint32_t p_height) {
	const uint32_t width = MAX(p_width, 1u);
	const uint32_t height = MAX(p_height, 1u);
	const uint64_t key = ((uint64_t)width << 32) | (uint64_t)height;
	if (const DummyAttachment *existing = dummy_attachments.getptr(key)) {
		return existing->view;
	}

	WGPUTextureDescriptor desc = {};
	desc.label = { "godot_dummy_attachment", WGPU_STRLEN };
	desc.dimension = WGPUTextureDimension_2D;
	desc.size = { width, height, 1 };
	desc.format = DUMMY_ATTACHMENT_FORMAT;
	desc.mipLevelCount = 1;
	desc.sampleCount = 1;
	desc.usage = WGPUTextureUsage_RenderAttachment;

	DummyAttachment created;
	created.texture = wgpuDeviceCreateTexture(device, &desc);
	ERR_FAIL_NULL_V(created.texture, nullptr);
	created.view = wgpuTextureCreateView(created.texture, nullptr);
	if (created.view == nullptr) {
		wgpuTextureDestroy(created.texture);
		wgpuTextureRelease(created.texture);
		ERR_FAIL_V(nullptr);
	}

	dummy_attachments.insert(key, created);
	return created.view;
}

void RenderingDeviceDriverWebGPU::render_pass_free(RenderPassID p_render_pass) {
	WGRenderPass *rp = (WGRenderPass *)(p_render_pass.id);
	delete rp;
}

// WebGPU loadOp=Clear clears the entire attachment, unlike Vulkan's render-area
// clear. A scissored triangle preserves neighboring shadow tiles. The viewport
// depth range supplies the clear value, avoiding a uniform upload per tile.
WGPURenderPipeline RenderingDeviceDriverWebGPU::_get_depth_rect_clear_pipeline(WGPUTextureFormat p_format, uint32_t p_samples) {
	const uint64_t key = (uint64_t(p_format) << 32) | p_samples;
	if (const WGPURenderPipeline *cached = depth_rect_clear_pipelines.getptr(key)) {
		return *cached;
	}
	const char *source = R"wgsl(
@vertex fn main(@builtin(vertex_index) index: u32) -> @builtin(position) vec4f {
    let x = f32((index << 1u) & 2u);
    let y = f32(index & 2u);
    return vec4f(x * 2.0 - 1.0, y * 2.0 - 1.0, 0.0, 1.0);
}
)wgsl";
	WGPUShaderSourceWGSL wgsl = {};
	wgsl.chain.sType = WGPUSType_ShaderSourceWGSL;
	wgsl.code = { source, WGPU_STRLEN };
	WGPUShaderModuleDescriptor module_desc = {};
	module_desc.nextInChain = &wgsl.chain;
	WGPUShaderModule module = wgpuDeviceCreateShaderModule(device, &module_desc);
	ERR_FAIL_NULL_V(module, nullptr);
	WGPUDepthStencilState depth = {};
	depth.format = p_format;
	depth.depthWriteEnabled = WGPUOptionalBool_True;
	depth.depthCompare = WGPUCompareFunction_Always;
	WGPURenderPipelineDescriptor desc = {};
	desc.label = { "depth atlas tile clear", WGPU_STRLEN };
	desc.vertex.module = module;
	desc.vertex.entryPoint = { "main", WGPU_STRLEN };
	desc.primitive.topology = WGPUPrimitiveTopology_TriangleList;
	desc.depthStencil = &depth;
	desc.multisample.count = p_samples;
	desc.multisample.mask = 0xffffffff;
	WGPURenderPipeline pipeline = wgpuDeviceCreateRenderPipeline(device, &desc);
	wgpuShaderModuleRelease(module);
	ERR_FAIL_NULL_V(pipeline, nullptr);
	depth_rect_clear_pipelines.insert(key, pipeline);
	return pipeline;
}

WGPURenderPipeline RenderingDeviceDriverWebGPU::_get_region_clear_pipeline(const LocalVector<WGPUTextureFormat> &p_color_formats, uint32_t p_color_mask, WGPUTextureFormat p_depth_format, bool p_clear_depth, bool p_clear_stencil, uint32_t p_samples) {
	String key = vformat("%d|%d|%d|%d|%d", p_color_mask, int(p_depth_format), int(p_clear_depth), int(p_clear_stencil), p_samples);
	for (WGPUTextureFormat format : p_color_formats) {
		key += "|" + itos(int(format));
	}
	if (const WGPURenderPipeline *cached = region_clear_pipelines.getptr(key)) {
		return *cached;
	}

	String source =
			"@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {\n"
			"  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));\n"
			"  return vec4f(p * 2.0 - 1.0, 0.0, 1.0);\n"
			"}\n";
	if (p_color_mask) {
		// Use the existing upload ring: one draw clears all selected attachments,
		// including integer/unblendable formats and HDR values. No blend constant
		// restrictions, per-clear buffer allocation or extra queue submission.
		source += vformat("@group(0) @binding(%d) var<storage, read> colors: array<vec4f, 8>;\n", PUSH_CONSTANT_RING_BINDING);
		source += "struct Output {\n";
		String body;
		for (uint32_t i = 0; i < p_color_formats.size(); i++) {
			if (!(p_color_mask & (1u << i))) {
				continue;
			}
			WGPUTextureSampleType sample_type = _texture_sample_type_for_format(p_color_formats[i]);
			const char *type = sample_type == WGPUTextureSampleType_Uint ? "vec4u" : (sample_type == WGPUTextureSampleType_Sint ? "vec4i" : "vec4f");
			source += vformat("  @location(%d) color%d: %s,\n", i, i, type);
			body += vformat("  result.color%d = %s(colors[%d]);\n", i, type, i);
		}
		source += "};\n@fragment fn fs() -> Output {\n  var result: Output;\n" + body + "  return result;\n}\n";
	} else {
		source += "@fragment fn fs() {}\n";
	}
	CharString utf8 = source.utf8();
	WGPUShaderSourceWGSL wgsl = {};
	wgsl.chain.sType = WGPUSType_ShaderSourceWGSL;
	wgsl.code = { utf8.get_data(), WGPU_STRLEN };
	WGPUShaderModuleDescriptor module_desc = {};
	module_desc.nextInChain = &wgsl.chain;
	WGPUShaderModule module = wgpuDeviceCreateShaderModule(device, &module_desc);
	ERR_FAIL_NULL_V(module, nullptr);

	LocalVector<WGPUColorTargetState> targets;
	for (uint32_t i = 0; i < p_color_formats.size(); i++) {
		WGPUColorTargetState target = {};
		target.format = p_color_formats[i];
		target.writeMask = (p_color_mask & (1u << i)) ? WGPUColorWriteMask_All : WGPUColorWriteMask_None;
		targets.push_back(target);
	}
	WGPUFragmentState fragment = {};
	fragment.module = module;
	fragment.entryPoint = { "fs", WGPU_STRLEN };
	fragment.targetCount = targets.size();
	fragment.targets = targets.ptr();

	WGPUDepthStencilState ds = {};
	if (p_depth_format != WGPUTextureFormat_Undefined) {
		ds.format = p_depth_format;
		ds.depthWriteEnabled = p_clear_depth ? WGPUOptionalBool_True : WGPUOptionalBool_False;
		ds.depthCompare = WGPUCompareFunction_Always;
		ds.stencilFront = { WGPUCompareFunction_Always, WGPUStencilOperation_Keep, WGPUStencilOperation_Keep,
			p_clear_stencil ? WGPUStencilOperation_Replace : WGPUStencilOperation_Keep };
		ds.stencilBack = ds.stencilFront;
		ds.stencilReadMask = 0xff;
		ds.stencilWriteMask = p_clear_stencil ? 0xff : 0;
	}
	WGPUPipelineLayoutDescriptor layout_desc = {};
	layout_desc.bindGroupLayoutCount = p_color_mask ? 1 : 0;
	layout_desc.bindGroupLayouts = p_color_mask ? &push_constant_bind_group_layout : nullptr;
	WGPUPipelineLayout layout = wgpuDeviceCreatePipelineLayout(device, &layout_desc);
	if (!layout) {
		wgpuShaderModuleRelease(module);
		ERR_FAIL_V(nullptr);
	}
	WGPURenderPipelineDescriptor desc = {};
	desc.label = { "partial attachment clear", WGPU_STRLEN };
	desc.layout = layout;
	desc.vertex.module = module;
	desc.vertex.entryPoint = { "vs", WGPU_STRLEN };
	desc.primitive.topology = WGPUPrimitiveTopology_TriangleList;
	desc.depthStencil = p_depth_format != WGPUTextureFormat_Undefined ? &ds : nullptr;
	desc.multisample.count = p_samples;
	desc.multisample.mask = 0xffffffff;
	desc.fragment = &fragment;
	WGPURenderPipeline pipeline = wgpuDeviceCreateRenderPipeline(device, &desc);
	wgpuPipelineLayoutRelease(layout);
	wgpuShaderModuleRelease(module);
	ERR_FAIL_NULL_V(pipeline, nullptr);
	region_clear_pipelines.insert(key, pipeline);
	return pipeline;
}

void RenderingDeviceDriverWebGPU::command_begin_render_pass(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, FramebufferID p_framebuffer, CommandBufferType p_cmd_buffer_type, const Rect2i &p_rect, VectorView<RenderPassClearValue> p_clear_values) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGRenderPass *rp = (WGRenderPass *)(p_render_pass.id);
	WGFramebuffer *fb = (WGFramebuffer *)(p_framebuffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(rp);
	ERR_FAIL_NULL(fb);

	perf.render_passes++;

	// End any active encoder.
	cmd->end_active_encoder();

	// Invalidate bind group state tracking (new encoder = clean state).
	cmd->invalidate_bind_groups();
	cmd->forget_bound_state();
	cmd->render_state.reset_dynamic_state();

	// Store render state.
	cmd->render_state.render_pass = rp;
	cmd->render_state.framebuffer = fb;
	cmd->render_state.current_subpass = 0;
	cmd->render_state.render_area_width = p_rect.size.x > 0 ? (uint32_t)p_rect.size.x : fb->width;
	cmd->render_state.render_area_height = p_rect.size.y > 0 ? (uint32_t)p_rect.size.y : fb->height;

	ERR_FAIL_COND(rp->subpasses.size() == 0);
	const WGRenderPass::SubpassInfo &subpass = rp->subpasses[0];

	// Track ONLY subpass-referenced attachments for intra-pass conflict detection.
	// Only textures in the actual render pass descriptor create sync scope constraints.
	cmd->render_state.reset_current_pass_attachments();
	for (uint32_t i = 0; i < subpass.color_references.size(); i++) {
		uint32_t att_idx = subpass.color_references[i].attachment;
		if (att_idx != RDD::AttachmentReference::UNUSED && att_idx < fb->attachments.size()) {
			WGTexture *tex = fb->attachments[att_idx];
			if (tex) {
				cmd->render_state.add_current_pass_attachment(tex->gpu_handle());
			}
		}
	}
	if (subpass.depth_stencil_reference.attachment != RDD::AttachmentReference::UNUSED &&
			subpass.depth_stencil_reference.attachment < fb->attachments.size()) {
		WGTexture *tex = fb->attachments[subpass.depth_stencil_reference.attachment];
		if (tex) {
			cmd->render_state.add_current_pass_attachment(tex->gpu_handle());
		}
	}

	// Render passes are separate usage scopes. Sampleable attachments do not
	// require a queue submission between passes; keep the encoder until the
	// normal submission path flushes its staged uploads and push constants.

	// --- Helper lambdas for op mapping ---
	auto map_load_op = [](AttachmentLoadOp op) -> WGPULoadOp {
		switch (op) {
			case ATTACHMENT_LOAD_OP_LOAD:
				return WGPULoadOp_Load;
			case ATTACHMENT_LOAD_OP_CLEAR:
				return WGPULoadOp_Clear;
			default:
				return WGPULoadOp_Clear; // DONT_CARE → Clear (WebGPU has no DONT_CARE; Clear is safest)
		}
	};
	auto map_store_op = [](AttachmentStoreOp op) -> WGPUStoreOp {
		switch (op) {
			case ATTACHMENT_STORE_OP_STORE:
				return WGPUStoreOp_Store;
			default:
				return WGPUStoreOp_Discard; // DONT_CARE
		}
	};

	// --- Build color attachments ---
	// clear_values is indexed by attachment index, matching Vulkan/Godot convention.
	LocalVector<WGPURenderPassColorAttachment> color_attachments;
	for (uint32_t i = 0; i < subpass.color_references.size(); i++) {
		const RDD::AttachmentReference &ref = subpass.color_references[i];

		WGPURenderPassColorAttachment att = {};
		att.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;

		if (ref.attachment == RDD::AttachmentReference::UNUSED) {
			// Unused attachment slot: provide a dummy null entry.
			att.view = nullptr;
			att.loadOp = WGPULoadOp_Load;
			att.storeOp = WGPUStoreOp_Discard;
			color_attachments.push_back(att);
			continue;
		}

		// Attachment view from framebuffer.
		if (ref.attachment < fb->attachment_views.size()) {
			att.view = fb->attachment_views[ref.attachment];
		}

		// Resolve target (MSAA).
		if (i < subpass.resolve_references.size()) {
			const RDD::AttachmentReference &res_ref = subpass.resolve_references[i];
			if (res_ref.attachment != RDD::AttachmentReference::UNUSED &&
					res_ref.attachment < fb->attachment_views.size()) {
				att.resolveTarget = fb->attachment_views[res_ref.attachment];
			}
		}

		// Load/store ops and clear value from attachment description.
		if (ref.attachment < rp->attachments.size()) {
			const RDD::Attachment &attach_desc = rp->attachments[ref.attachment];
			att.loadOp = map_load_op(attach_desc.load_op);
			// WebGPU emulates Vulkan subpasses as separate render passes.
			// For the first subpass in a multi-subpass pass, force Store to
			// preserve MSAA data for subsequent subpasses (e.g. transparent pass).
			if (rp->subpasses.size() > 1) {
				att.storeOp = WGPUStoreOp_Store;
			} else {
				att.storeOp = map_store_op(attach_desc.store_op);
			}

			if (att.loadOp == WGPULoadOp_Clear && ref.attachment < p_clear_values.size()) {
				const Color &c = p_clear_values[ref.attachment].color;
				att.clearValue = { c.r, c.g, c.b, c.a };
			}

			// WebGPU swap chain textures have undefined content each frame.
			// Force LOAD→CLEAR so the alpha channel starts at 1.0 (opaque).
			if (rp->is_swap_chain_pass && att.loadOp == WGPULoadOp_Load) {
				att.loadOp = WGPULoadOp_Clear;
				att.clearValue = { 0.0, 0.0, 0.0, 1.0 };
			}
		} else {
			att.loadOp = WGPULoadOp_Load;
			att.storeOp = WGPUStoreOp_Store;
		}

		color_attachments.push_back(att);
	}

	// --- Build depth/stencil attachment ---
	WGPURenderPassDepthStencilAttachment ds_att = {};
	WGPURenderPassDepthStencilAttachment *ds_att_ptr = nullptr;

	const RDD::AttachmentReference &ds_ref = subpass.depth_stencil_reference;
	if (ds_ref.attachment != RDD::AttachmentReference::UNUSED &&
			ds_ref.attachment < fb->attachment_views.size()) {
		ds_att.view = fb->attachment_views[ds_ref.attachment];

		if (ds_ref.attachment < rp->attachments.size()) {
			const RDD::Attachment &attach_desc = rp->attachments[ds_ref.attachment];
			WGPUTextureFormat wgpu_fmt = _data_format_to_wgpu(attach_desc.format);
			bool has_depth = is_depth_format_wgpu(wgpu_fmt);
			bool has_stencil = has_stencil_wgpu(wgpu_fmt);

			if (has_depth) {
				ds_att.depthLoadOp = map_load_op(attach_desc.load_op);
				// Force Store for multi-subpass passes (see color attachment comment).
				if (rp->subpasses.size() > 1) {
					ds_att.depthStoreOp = WGPUStoreOp_Store;
				} else {
					ds_att.depthStoreOp = map_store_op(attach_desc.store_op);
				}
				if (ds_att.depthLoadOp == WGPULoadOp_Clear && ds_ref.attachment < p_clear_values.size()) {
					ds_att.depthClearValue = p_clear_values[ds_ref.attachment].depth;
				} else {
					ds_att.depthClearValue = 1.0f;
				}

			} else {
				ds_att.depthLoadOp = WGPULoadOp_Undefined;
				ds_att.depthStoreOp = WGPUStoreOp_Undefined;
				ds_att.depthReadOnly = true;
			}

			if (has_stencil) {
				ds_att.stencilLoadOp = map_load_op(attach_desc.stencil_load_op);
				// Force Store for multi-subpass passes (see color attachment comment).
				if (rp->subpasses.size() > 1) {
					ds_att.stencilStoreOp = WGPUStoreOp_Store;
				} else {
					ds_att.stencilStoreOp = map_store_op(attach_desc.stencil_store_op);
				}
				if (ds_att.stencilLoadOp == WGPULoadOp_Clear && ds_ref.attachment < p_clear_values.size()) {
					ds_att.stencilClearValue = p_clear_values[ds_ref.attachment].stencil;
				}
			} else {
				ds_att.stencilLoadOp = WGPULoadOp_Undefined;
				ds_att.stencilStoreOp = WGPUStoreOp_Undefined;
				ds_att.stencilReadOnly = true;
			}
		} else {
			// Fallback: load and store everything.
			ds_att.depthLoadOp = WGPULoadOp_Load;
			ds_att.depthStoreOp = WGPUStoreOp_Store;
			ds_att.depthClearValue = 1.0f;
			ds_att.stencilLoadOp = WGPULoadOp_Load;
			ds_att.stencilStoreOp = WGPUStoreOp_Store;
		}
		ds_att_ptr = &ds_att;
	}

	// Vulkan limits attachment clears/discards to the render area; WebGPU load
	// and store ops affect the whole texture. Preserve neighbors and clear the
	// requested rectangle with one draw in this pass. The depth-atlas fast path
	// retains its uniform-free draw.
	WGPURenderPipeline region_clear_pipeline = nullptr;
	uint32_t region_color_mask = 0;
	uint32_t region_color_offset = 0;
	float region_depth = 0.0f;
	uint32_t region_stencil = 0;
	Rect2i region = p_rect.intersection(Rect2i(0, 0, fb->width, fb->height));
	if (!rp->is_swap_chain_pass && region.has_area() && region != Rect2i(0, 0, fb->width, fb->height)) {
		ERR_FAIL_COND(color_attachments.size() > 8);
		LocalVector<WGPUTextureFormat> formats;
		float colors[8][4] = {};
		uint32_t samples = 1;
		for (uint32_t i = 0; i < color_attachments.size(); i++) {
			WGPURenderPassColorAttachment &att = color_attachments[i];
			WGPUTextureFormat format = WGPUTextureFormat_Undefined;
			uint32_t index = subpass.color_references[i].attachment;
			if (att.view && index < fb->attachments.size() && fb->attachments[index]) {
				format = fb->attachments[index]->format;
				samples = fb->attachments[index]->sample_count;
				att.storeOp = WGPUStoreOp_Store;
				if (att.loadOp == WGPULoadOp_Clear) {
					region_color_mask |= 1u << i;
					colors[i][0] = att.clearValue.r;
					colors[i][1] = att.clearValue.g;
					colors[i][2] = att.clearValue.b;
					colors[i][3] = att.clearValue.a;
					att.loadOp = WGPULoadOp_Load;
				}
			}
			formats.push_back(format);
		}
		bool clear_depth = false;
		bool clear_stencil = false;
		WGPUTextureFormat depth_format = WGPUTextureFormat_Undefined;
		if (ds_att_ptr && ds_ref.attachment < fb->attachments.size() && fb->attachments[ds_ref.attachment]) {
			depth_format = fb->attachments[ds_ref.attachment]->format;
			samples = fb->attachments[ds_ref.attachment]->sample_count;
			if (is_depth_format_wgpu(depth_format)) {
				clear_depth = ds_att.depthLoadOp == WGPULoadOp_Clear;
				region_depth = ds_att.depthClearValue;
				ds_att.depthLoadOp = WGPULoadOp_Load;
				ds_att.depthStoreOp = WGPUStoreOp_Store;
			}
			if (has_stencil_wgpu(depth_format)) {
				clear_stencil = ds_att.stencilLoadOp == WGPULoadOp_Clear;
				region_stencil = ds_att.stencilClearValue;
				ds_att.stencilLoadOp = WGPULoadOp_Load;
				ds_att.stencilStoreOp = WGPUStoreOp_Store;
			}
		}
		if (clear_depth && !clear_stencil && formats.is_empty()) {
			region_clear_pipeline = _get_depth_rect_clear_pipeline(depth_format, samples);
		} else if (region_color_mask || clear_depth || clear_stencil) {
			region_clear_pipeline = _get_region_clear_pipeline(formats, region_color_mask, depth_format, clear_depth, clear_stencil, samples);
		}
		if (region_color_mask) {
			// Reserve before beginning the pass, so ring exhaustion never restarts
			// a just-started clear pass. Ordinary writes stay batched at submit.
			if (push_constant_ring_offset + PUSH_CONSTANT_SLOT_ALIGNMENT > PUSH_CONSTANT_RING_SIZE) {
				_ensure_push_constant_space(cmd, PUSH_CONSTANT_SLOT_ALIGNMENT);
			}
			region_color_offset = push_constant_ring_offset;
			memcpy(push_constant_shadow + region_color_offset, colors, sizeof(colors));
			push_constant_shadow_dirty_start = MIN(push_constant_shadow_dirty_start, region_color_offset);
			push_constant_ring_offset += PUSH_CONSTANT_SLOT_ALIGNMENT;
			push_constant_shadow_dirty_end = MAX(push_constant_shadow_dirty_end, push_constant_ring_offset);
		}
	}

	// --- Begin render pass ---
	// --- Diagnostic: verify swap chain view maps to correct JS object ---
#if defined(WEBGPU_VERBOSE) && defined(__EMSCRIPTEN__)
	if (rp->is_swap_chain_pass && color_attachments.size() > 0) {
		static int _sc_view_log = 0;
		if (_sc_view_log < 5) {
			WGPUTextureView view = color_attachments[0].view;
			int load_op_int = (int)color_attachments[0].loadOp;
			int store_op_int = (int)color_attachments[0].storeOp;
			EM_ASM({
				var viewPtr = $0;
				var jsView = WebGPU.getJsObject(viewPtr);
				var viewType = jsView ? jsView.constructor.name : 'null';
				var viewLabel = jsView ? jsView.label : 'N/A';
				console.log('[SC-VIEW#' + $3 + '] viewPtr=' + viewPtr +
					' jsType=' + viewType +
					' label=' + viewLabel +
					' loadOp=' + $1 + ' storeOp=' + $2);
				// Check if the view's texture matches the canvas surface texture.
				var canvas = document.querySelector('#canvas');
				if (canvas) {
					var ctx = canvas.getContext('webgpu');
					if (ctx) {
						try {
							var surfTex = ctx.getCurrentTexture();
							var surfView = surfTex.createView();
							console.log('[SC-VIEW#' + $3 + '] surfaceTex=' + surfTex.width + 'x' + surfTex.height +
								' fmt=' + surfTex.format + ' usage=' + surfTex.usage);
						} catch (e) {
							console.log('[SC-VIEW#' + $3 + '] getCurrentTexture error: ' + e.message);
						}
					}
				} }, (int)(uintptr_t)view, load_op_int, store_op_int, _sc_view_log);
			_sc_view_log++;
		}
	}
#endif // WEBGPU_VERBOSE

	// A pass that produces only side effects (the cluster builder's atomics) declares
	// no attachments at all, which WebGPU does not allow. Give it a throwaway one;
	// render_pipeline_create substitutes the matching target on the pipeline side.
	if (color_attachments.is_empty() && ds_att_ptr == nullptr) {
		WGPUTextureView dummy_view = _get_dummy_attachment_view(cmd->render_state.render_area_width, cmd->render_state.render_area_height);
		if (dummy_view != nullptr) {
			WGPURenderPassColorAttachment dummy = {};
			dummy.view = dummy_view;
			dummy.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
			dummy.loadOp = WGPULoadOp_Clear;
			dummy.storeOp = WGPUStoreOp_Discard;
			color_attachments.push_back(dummy);
		}
	}

	WGPURenderPassDescriptor pass_desc = {};
	pass_desc.colorAttachmentCount = color_attachments.size();
	pass_desc.colorAttachments = color_attachments.ptr();
	pass_desc.depthStencilAttachment = ds_att_ptr;

	cmd->render_encoder = wgpuCommandEncoderBeginRenderPass(cmd->encoder, &pass_desc);
	cmd->active_encoder = WGCommandBuffer::RENDER;

	if (region_clear_pipeline) {
		wgpuRenderPassEncoderSetPipeline(cmd->render_encoder, region_clear_pipeline);
		wgpuRenderPassEncoderSetViewport(cmd->render_encoder, (float)region.position.x, (float)region.position.y,
				(float)region.size.x, (float)region.size.y, region_depth, region_depth);
		wgpuRenderPassEncoderSetScissorRect(cmd->render_encoder, region.position.x, region.position.y, region.size.x, region.size.y);
		wgpuRenderPassEncoderSetStencilReference(cmd->render_encoder, region_stencil);
		if (region_color_mask) {
			wgpuRenderPassEncoderSetBindGroup(cmd->render_encoder, 0, push_constant_bind_group, 1, &region_color_offset);
			perf.set_bind_group_calls++;
		}
		wgpuRenderPassEncoderDraw(cmd->render_encoder, 3, 1, 0, 0);
		perf.draw_calls++;
		perf.set_pipeline_calls++;
	}

	// Reset cached state — new render pass requires binding everything fresh.
	cmd->render_state.current_pipeline = nullptr;
	cmd->render_state.current_index_buffer = nullptr;
	cmd->render_state.current_index_offset = 0;
	memset(cmd->render_state.current_vertex_buffers, 0, sizeof(cmd->render_state.current_vertex_buffers));
	memset(cmd->render_state.current_vertex_offsets, 0, sizeof(cmd->render_state.current_vertex_offsets));
}

void RenderingDeviceDriverWebGPU::command_end_render_pass(CommandBufferID p_cmd_buffer) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);

	// Temporary: log render pass ends to track pass boundaries.
	static int _rp_end_log = 0;
	if (_rp_end_log < 30) {
		WEBGPU_DIAG({ console.log('[RP-END#' + $0 + '] ' + $1 + 'x' + $2); }, _rp_end_log, cmd->render_state.render_area_width, cmd->render_state.render_area_height);
		_rp_end_log++;
	}

	if (cmd->render_encoder) {
		wgpuRenderPassEncoderEnd(cmd->render_encoder);
		wgpuRenderPassEncoderRelease(cmd->render_encoder);
		cmd->render_encoder = nullptr;
	}
	cmd->active_encoder = WGCommandBuffer::NONE;
	cmd->render_state = {};
}

void RenderingDeviceDriverWebGPU::command_next_render_subpass(CommandBufferID p_cmd_buffer, CommandBufferType p_cmd_buffer_type) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);

	// End current render pass encoder.
	if (cmd->render_encoder) {
		wgpuRenderPassEncoderEnd(cmd->render_encoder);
		wgpuRenderPassEncoderRelease(cmd->render_encoder);
		cmd->render_encoder = nullptr;
	}

	// Advance to next subpass.
	cmd->render_state.current_subpass++;

	WGRenderPass *rp = cmd->render_state.render_pass;
	WGFramebuffer *fb = cmd->render_state.framebuffer;
	ERR_FAIL_NULL(rp);
	ERR_FAIL_NULL(fb);
	ERR_FAIL_COND(cmd->render_state.current_subpass >= rp->subpasses.size());

	const WGRenderPass::SubpassInfo &subpass = rp->subpasses[cmd->render_state.current_subpass];

	// --- Build color attachments for the new subpass ---
	// For subsequent subpasses, we LOAD (not clear) color/depth since we want to preserve
	// what was drawn in previous subpasses on shared attachments.
	LocalVector<WGPURenderPassColorAttachment> color_attachments;
	for (uint32_t i = 0; i < subpass.color_references.size(); i++) {
		const RDD::AttachmentReference &ref = subpass.color_references[i];

		WGPURenderPassColorAttachment att = {};
		att.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;

		if (ref.attachment == RDD::AttachmentReference::UNUSED) {
			att.view = nullptr;
			att.loadOp = WGPULoadOp_Load;
			att.storeOp = WGPUStoreOp_Discard;
			color_attachments.push_back(att);
			continue;
		}

		if (ref.attachment < fb->attachment_views.size()) {
			att.view = fb->attachment_views[ref.attachment];
		}

		// Resolve target (MSAA).
		if (i < subpass.resolve_references.size()) {
			const RDD::AttachmentReference &res_ref = subpass.resolve_references[i];
			if (res_ref.attachment != RDD::AttachmentReference::UNUSED &&
					res_ref.attachment < fb->attachment_views.size()) {
				att.resolveTarget = fb->attachment_views[res_ref.attachment];
			}
		}

		// Load from previous subpass output, store for next use.
		att.loadOp = WGPULoadOp_Load;
		att.storeOp = WGPUStoreOp_Store;

		color_attachments.push_back(att);
	}

	// --- Build depth/stencil attachment ---
	WGPURenderPassDepthStencilAttachment ds_att = {};
	WGPURenderPassDepthStencilAttachment *ds_att_ptr = nullptr;

	const RDD::AttachmentReference &ds_ref = subpass.depth_stencil_reference;
	if (ds_ref.attachment != RDD::AttachmentReference::UNUSED &&
			ds_ref.attachment < fb->attachment_views.size()) {
		ds_att.view = fb->attachment_views[ds_ref.attachment];

		if (ds_ref.attachment < rp->attachments.size()) {
			const RDD::Attachment &attach_desc = rp->attachments[ds_ref.attachment];
			WGPUTextureFormat wgpu_fmt = _data_format_to_wgpu(attach_desc.format);
			bool has_depth = is_depth_format_wgpu(wgpu_fmt);
			bool has_stencil = has_stencil_wgpu(wgpu_fmt);

			if (has_depth) {
				ds_att.depthLoadOp = WGPULoadOp_Load;
				ds_att.depthStoreOp = WGPUStoreOp_Store;
				ds_att.depthClearValue = 0.0f;
			} else {
				ds_att.depthLoadOp = WGPULoadOp_Undefined;
				ds_att.depthStoreOp = WGPUStoreOp_Undefined;
				ds_att.depthReadOnly = true;
			}

			if (has_stencil) {
				ds_att.stencilLoadOp = WGPULoadOp_Load;
				ds_att.stencilStoreOp = WGPUStoreOp_Store;
			} else {
				ds_att.stencilLoadOp = WGPULoadOp_Undefined;
				ds_att.stencilStoreOp = WGPUStoreOp_Undefined;
				ds_att.stencilReadOnly = true;
			}
		} else {
			ds_att.depthLoadOp = WGPULoadOp_Load;
			ds_att.depthStoreOp = WGPUStoreOp_Store;
			ds_att.depthClearValue = 1.0f;
			ds_att.stencilLoadOp = WGPULoadOp_Load;
			ds_att.stencilStoreOp = WGPUStoreOp_Store;
		}
		ds_att_ptr = &ds_att;
	}

	// --- Begin new render pass for this subpass ---
	if (color_attachments.is_empty() && ds_att_ptr == nullptr) {
		WGPUTextureView dummy_view = _get_dummy_attachment_view(
				cmd->render_state.render_area_width,
				cmd->render_state.render_area_height);
		if (dummy_view != nullptr) {
			WGPURenderPassColorAttachment dummy = {};
			dummy.view = dummy_view;
			dummy.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
			dummy.loadOp = WGPULoadOp_Clear;
			dummy.storeOp = WGPUStoreOp_Discard;
			color_attachments.push_back(dummy);
		}
	}

	WGPURenderPassDescriptor pass_desc = {};
	pass_desc.colorAttachmentCount = color_attachments.size();
	pass_desc.colorAttachments = color_attachments.ptr();
	pass_desc.depthStencilAttachment = ds_att_ptr;

	cmd->render_encoder = wgpuCommandEncoderBeginRenderPass(cmd->encoder, &pass_desc);
	cmd->active_encoder = WGCommandBuffer::RENDER;

	// Reset pipeline state — new render pass requires re-binding everything.
	cmd->invalidate_bind_groups();
	cmd->forget_bound_state();
	cmd->render_state.replay_dynamic_state(cmd->render_encoder);
	cmd->render_state.current_pipeline = nullptr;
	cmd->render_state.current_index_buffer = nullptr;
	cmd->render_state.current_index_offset = 0;
	memset(cmd->render_state.current_vertex_buffers, 0, sizeof(cmd->render_state.current_vertex_buffers));
	memset(cmd->render_state.current_vertex_offsets, 0, sizeof(cmd->render_state.current_vertex_offsets));
}

void RenderingDeviceDriverWebGPU::command_render_set_viewport(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_viewports) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->render_encoder);

	if (p_viewports.size() > 0) {
		const Rect2i &vp = p_viewports[0]; // WebGPU supports only one viewport.
		float *v = cmd->render_state.viewport;
		v[0] = (float)vp.position.x;
		v[1] = (float)vp.position.y;
		v[2] = (float)vp.size.x;
		v[3] = (float)vp.size.y;
		v[4] = 0.0f;
		v[5] = 1.0f;
		cmd->render_state.viewport_set = true;
		wgpuRenderPassEncoderSetViewport(cmd->render_encoder, v[0], v[1], v[2], v[3], v[4], v[5]);
	}
}

void RenderingDeviceDriverWebGPU::command_render_set_scissor(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_scissors) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->render_encoder);

	if (p_scissors.size() > 0) {
		const Rect2i &sr = p_scissors[0];
		uint32_t x = MAX(sr.position.x, 0);
		uint32_t y = MAX(sr.position.y, 0);
		uint32_t w = MAX(sr.size.x, 0);
		uint32_t h = MAX(sr.size.y, 0);
		// Scissors use framebuffer coordinates. A tile's width/height is not
		// an upper bound when its render area starts away from the origin.
		// Clamp only to the actual attachment extent required by WebGPU.
		uint32_t clamp_w = 0;
		uint32_t clamp_h = 0;
		if (cmd->render_state.framebuffer) {
			uint32_t fb_w = cmd->render_state.framebuffer->width;
			uint32_t fb_h = cmd->render_state.framebuffer->height;
			// Use actual attachment texture dimensions when available — fb->width/height
			// may reflect the Godot-level render-area (window size) rather than the GPU
			// texture size, which is what WebGPU validates the scissor rect against.
			const WGFramebuffer *wgfb = cmd->render_state.framebuffer;
			if (!wgfb->attachments.is_empty() && wgfb->attachments[0] != nullptr) {
				fb_w = wgfb->attachments[0]->width;
				fb_h = wgfb->attachments[0]->height;
			}
			clamp_w = fb_w;
			clamp_h = fb_h;
		}
		if (clamp_w > 0 && clamp_h > 0) {
			if (x >= clamp_w || y >= clamp_h) {
				w = 0;
				h = 0;
				x = 0;
				y = 0;
			} else {
				w = MIN(w, clamp_w - x);
				h = MIN(h, clamp_h - y);
			}
		}
		cmd->render_state.scissor[0] = x;
		cmd->render_state.scissor[1] = y;
		cmd->render_state.scissor[2] = w;
		cmd->render_state.scissor[3] = h;
		cmd->render_state.scissor_set = true;
		wgpuRenderPassEncoderSetScissorRect(cmd->render_encoder, x, y, w, h);
	}
}

void RenderingDeviceDriverWebGPU::command_render_clear_attachments(CommandBufferID p_cmd_buffer, VectorView<AttachmentClear> p_attachment_clears, VectorView<Rect2i> p_rects) {
	// WebGPU has no mid-pass clear. Options:
	// (a) End pass, do a clear pass, restart — simplest.
	// (b) Draw full-screen quad with clear color.
	// TODO: Implement option (a).
	WARN_PRINT_ONCE("WebGPU: command_render_clear_attachments not yet implemented.");
}

void RenderingDeviceDriverWebGPU::command_bind_render_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGPipelineWrapper *pw = (WGPipelineWrapper *)(p_pipeline.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(pw);
	ERR_FAIL_COND(!cmd->render_encoder);

	if (cmd->render_state.current_pipeline == pw) {
		return; // Pipeline already bound, skip redundant call.
	}

	wgpuRenderPassEncoderSetPipeline(cmd->render_encoder, pw->render_handle);
	wgpuRenderPassEncoderSetStencilReference(cmd->render_encoder, pw->stencil_reference);
	cmd->render_state.current_pipeline = pw;
	perf.set_pipeline_calls++;

	// Pre-bind empty bind groups at pipeline layout gap slots.
	// Firefox/wgpu requires all bind group indices to be set before draw calls.
	if (pw->shader) {
		for (uint32_t gap_idx : pw->shader->gap_bind_group_indices) {
			wgpuRenderPassEncoderSetBindGroup(cmd->render_encoder, gap_idx, empty_bind_group, 0, nullptr);
			perf.gap_bind_group_calls++;
		}
	}
}

void RenderingDeviceDriverWebGPU::command_bind_render_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->render_encoder);

	// The graph can bind sets before binding their pipeline. Adapt to the shader
	// RD names, not whichever pipeline happened to be bound by the previous draw.
	WGShader *pipeline_shader = (WGShader *)p_shader.id;
	if (!pipeline_shader && cmd->render_state.current_pipeline) {
		pipeline_shader = cmd->render_state.current_pipeline->shader;
	}
	if (pipeline_shader) {
		ERR_FAIL_COND(!_ensure_shader_layout(pipeline_shader));
	}

	// Diagnostic: log texture bindings and push constant info on swap chain pass.
	// Invalidate bind group tracking if the pipeline shader changed.
	if (pipeline_shader != cmd->bound_shader) {
		cmd->invalidate_bind_groups();
		cmd->bound_shader = pipeline_shader;
	}

	// Diagnostic: detect the sync-scope conflict that's causing the
	// "includes writable usage and another usage in the same synchronization
	// scope" validation error. This fires whenever a bound texture's parent
	// matches a framebuffer attachment's parent. Limited to a few prints so
	// we don't spam the console after a match.
	static int _sync_conflict_log_count = 0;
	WGFramebuffer *_cur_fb = cmd->render_state.framebuffer;
	if (_cur_fb && _sync_conflict_log_count < 20) {
		for (uint32_t i = 0; i < p_set_count; i++) {
			WGUniformSet *us = (WGUniformSet *)(p_uniform_sets[i].id);
			if (!us) {
				continue;
			}
			for (const KeyValue<uint32_t, WGTexture *> &kv : us->bound_textures) {
				WGTexture *btex = kv.value;
				if (!btex || !btex->view_source) {
					continue;
				}
				for (uint32_t a = 0; a < _cur_fb->attachments.size(); a++) {
					WGTexture *atex = _cur_fb->attachments[a];
					if (!atex) {
						continue;
					}
					WGPUTexture a_src = atex->gpu_handle();
					if (a_src == btex->view_source) {
						_sync_conflict_log_count++;
						if (_sync_conflict_log_count >= 20) {
							break;
						}
					}
				}
				if (_sync_conflict_log_count >= 20) {
					break;
				}
			}
			if (_sync_conflict_log_count >= 20) {
				break;
			}
		}
	}

	// Task 7.5: Unpack 4-bit frame indices from p_dynamic_offsets as we walk the sets.
	// Every set with `us->dynamic_buffers.size()` entries consumes that many 4-bit
	// slots in the mask (in binding order, matching uniform_sets_get_dynamic_offsets).
	static constexpr uint32_t MAX_DYNAMIC_BUFFERS = 8;
	uint32_t dyn_shift = 0;

	for (uint32_t i = 0; i < p_set_count; i++) {
		WGUniformSet *us = (WGUniformSet *)(p_uniform_sets[i].id);
		if (us && us->handle) {
			uint32_t set_idx = p_first_set_index + i;

			// Get a bind group compatible with the current pipeline's BGL.
			WGPUBindGroup bg_to_bind = _get_compatible_bind_group(us, pipeline_shader, set_idx);

			// Unpack dynamic offsets for this set's material dynamic buffers, in binding order.
			uint32_t set_dyn_offsets[MAX_DYNAMIC_BUFFERS] = {};
			uint32_t num_dyn = us->dynamic_buffers.size();
			if (num_dyn > MAX_DYNAMIC_BUFFERS) {
				num_dyn = MAX_DYNAMIC_BUFFERS;
			}
			for (uint32_t j = 0; j < num_dyn; j++) {
				uint32_t frame_idx = (p_dynamic_offsets >> dyn_shift) & 0xFu;
				dyn_shift += 4u;
				const WGBuffer *dbuf = us->dynamic_buffers[j];
				set_dyn_offsets[j] = (uint32_t)(frame_idx * (dbuf ? dbuf->per_frame_size : 0));
			}

			const bool is_pc_merged = (pipeline_shader && pipeline_shader->push_constant_size > 0 &&
					set_idx == pipeline_shader->push_constant_bind_group &&
					pipeline_shader->merged_pc_group_layout != nullptr);

			if (is_pc_merged) {
				// PC ring buffer is at PUSH_CONSTANT_RING_BINDING (120) — the highest
				// binding in the merged group, so its dynamic offset is appended last.
				// Save the material offsets so _flush_push_constants can preserve them
				// while patching in the real PC ring offset before each draw.
				cmd->pc_group_material_dyn_count = num_dyn;
				for (uint32_t j = 0; j < num_dyn && j < WGCommandBuffer::MAX_PC_GROUP_MATERIAL_DYN; j++) {
					cmd->pc_group_material_dyn_offsets[j] = set_dyn_offsets[j];
				}
				// Append last-flushed PC ring offset so the draw is correct even if
				// _flush_push_constants doesn't fire (e.g. firstInstance optimization).
				if (num_dyn < MAX_DYNAMIC_BUFFERS) {
					set_dyn_offsets[num_dyn] = cmd->last_flushed_pc_offset;
					num_dyn++;
				}
				cmd->current_pc_bind_group = bg_to_bind;
				wgpuRenderPassEncoderSetBindGroup(cmd->render_encoder, set_idx, bg_to_bind, num_dyn, set_dyn_offsets);
				perf.set_bind_group_calls++;
				// Save full state for mid-pass restart.
				if (set_idx < WGCommandBuffer::MAX_BIND_GROUPS) {
					auto &bs = cmd->last_bound_state[set_idx];
					bs.group = bg_to_bind;
					bs.dynamic_offset_count = num_dyn;
					for (uint32_t j = 0; j < num_dyn && j < WGCommandBuffer::MAX_BIND_GROUP_DYN_OFFSETS; j++) {
						bs.dynamic_offsets[j] = set_dyn_offsets[j];
					}
				}
				// PC group always rebinds per draw (via _flush_push_constants); don't cache.
				if (set_idx < WGCommandBuffer::MAX_BIND_GROUPS) {
					cmd->bound_bind_groups[set_idx] = nullptr;
				}
			} else if (pipeline_shader && pipeline_shader->push_constant_size > 0 &&
					set_idx == pipeline_shader->push_constant_bind_group) {
				// PC group, but shader has no merged layout → just clear the PC pointer.
				cmd->current_pc_bind_group = nullptr;
				cmd->pc_group_material_dyn_count = 0;
				wgpuRenderPassEncoderSetBindGroup(cmd->render_encoder, set_idx, bg_to_bind, num_dyn, num_dyn ? set_dyn_offsets : nullptr);
				perf.set_bind_group_calls++;
				// Save full state for mid-pass restart.
				if (set_idx < WGCommandBuffer::MAX_BIND_GROUPS) {
					auto &bs = cmd->last_bound_state[set_idx];
					bs.group = bg_to_bind;
					bs.dynamic_offset_count = num_dyn;
					for (uint32_t j = 0; j < num_dyn && j < WGCommandBuffer::MAX_BIND_GROUP_DYN_OFFSETS; j++) {
						bs.dynamic_offsets[j] = set_dyn_offsets[j];
					}
					cmd->bound_bind_groups[set_idx] = num_dyn > 0 ? nullptr : bg_to_bind;
				}
			} else if (num_dyn > 0) {
				// Non-PC material offsets stay constant between updates. Include the
				// complete tuple so rotating a buffer's frame slice still rebinds.
				if (cmd->is_bind_group_bound(set_idx, bg_to_bind, num_dyn, set_dyn_offsets)) {
					continue;
				}
				wgpuRenderPassEncoderSetBindGroup(cmd->render_encoder, set_idx, bg_to_bind, num_dyn, set_dyn_offsets);
				perf.set_bind_group_calls++;
				// Save full state for mid-pass restart.
				if (set_idx < WGCommandBuffer::MAX_BIND_GROUPS) {
					auto &bs = cmd->last_bound_state[set_idx];
					bs.group = bg_to_bind;
					bs.dynamic_offset_count = num_dyn;
					for (uint32_t j = 0; j < num_dyn && j < WGCommandBuffer::MAX_BIND_GROUP_DYN_OFFSETS; j++) {
						bs.dynamic_offsets[j] = set_dyn_offsets[j];
					}
					cmd->bound_bind_groups[set_idx] = bg_to_bind;
				}
			} else {
				// Static non-PC set — skip if already bound.
				if (set_idx < WGCommandBuffer::MAX_BIND_GROUPS && cmd->bound_bind_groups[set_idx] == bg_to_bind) {
					continue;
				}
				wgpuRenderPassEncoderSetBindGroup(cmd->render_encoder, set_idx, bg_to_bind, 0, nullptr);
				perf.set_bind_group_calls++;
				// Save full state for mid-pass restart.
				if (set_idx < WGCommandBuffer::MAX_BIND_GROUPS) {
					auto &bs = cmd->last_bound_state[set_idx];
					bs.group = bg_to_bind;
					bs.dynamic_offset_count = 0;
					cmd->bound_bind_groups[set_idx] = bg_to_bind;
				}
			}
		}
	}
}

void RenderingDeviceDriverWebGPU::command_render_draw(CommandBufferID p_cmd_buffer, uint32_t p_vertex_count, uint32_t p_instance_count, uint32_t p_base_vertex, uint32_t p_first_instance) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->render_encoder);

	if (cmd->render_state.current_pipeline) {
		_flush_push_constants(cmd, cmd->render_state.current_pipeline->shader);
	}

	perf.draw_calls++;
	if (p_first_instance > 0) {
		perf.first_instance_draws++;
	}
	wgpuRenderPassEncoderDraw(cmd->render_encoder, p_vertex_count, p_instance_count, p_base_vertex, p_first_instance);
}

void RenderingDeviceDriverWebGPU::command_render_draw_indexed(CommandBufferID p_cmd_buffer, uint32_t p_index_count, uint32_t p_instance_count, uint32_t p_first_index, int32_t p_vertex_offset, uint32_t p_first_instance) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->render_encoder);

	WGPipelineWrapper *pw = cmd->render_state.current_pipeline;
	if (pw) {
		_flush_push_constants(cmd, pw->shader);
		// For strip topologies, ensure the pipeline variant matches the bound index format.
		// Always select the correct variant — the format may have changed since pipeline bind.
		if (pw->is_strip && pw->render_handle_u16) {
			WGPURenderPipeline needed = (cmd->render_state.current_index_format == WGPUIndexFormat_Uint16)
					? pw->render_handle_u16
					: pw->render_handle;
			wgpuRenderPassEncoderSetPipeline(cmd->render_encoder, needed);
		}
	}

	perf.draw_calls++;
	if (p_first_instance > 0) {
		perf.first_instance_draws++;
	}
	wgpuRenderPassEncoderDrawIndexed(cmd->render_encoder, p_index_count, p_instance_count, p_first_index, p_vertex_offset, p_first_instance);
}

void RenderingDeviceDriverWebGPU::command_render_draw_indexed_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGBuffer *indirect = (WGBuffer *)(p_indirect_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(indirect);
	ERR_FAIL_COND(!cmd->render_encoder);

	WGPipelineWrapper *pw = cmd->render_state.current_pipeline;
	if (pw) {
		_flush_push_constants(cmd, pw->shader);
		if (pw->is_strip && pw->render_handle_u16) {
			WGPURenderPipeline needed = (cmd->render_state.current_index_format == WGPUIndexFormat_Uint16)
					? pw->render_handle_u16
					: pw->render_handle;
			wgpuRenderPassEncoderSetPipeline(cmd->render_encoder, needed);
		}
	}

	// WebGPU has no multi-draw-indirect — must loop.
	for (uint32_t i = 0; i < p_draw_count; i++) {
		wgpuRenderPassEncoderDrawIndexedIndirect(cmd->render_encoder, indirect->handle, p_offset + i * p_stride);
	}
}

void RenderingDeviceDriverWebGPU::command_render_draw_indexed_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	// TODO: Read count from buffer (requires async readback). For now, use max count.
	command_render_draw_indexed_indirect(p_cmd_buffer, p_indirect_buffer, p_offset, p_max_draw_count, p_stride);
}

void RenderingDeviceDriverWebGPU::command_render_draw_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGBuffer *indirect = (WGBuffer *)(p_indirect_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(indirect);
	ERR_FAIL_COND(!cmd->render_encoder);

	if (cmd->render_state.current_pipeline) {
		_flush_push_constants(cmd, cmd->render_state.current_pipeline->shader);
	}

	for (uint32_t i = 0; i < p_draw_count; i++) {
		wgpuRenderPassEncoderDrawIndirect(cmd->render_encoder, indirect->handle, p_offset + i * p_stride);
	}
}

void RenderingDeviceDriverWebGPU::command_render_draw_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	command_render_draw_indirect(p_cmd_buffer, p_indirect_buffer, p_offset, p_max_draw_count, p_stride);
}

void RenderingDeviceDriverWebGPU::command_render_bind_vertex_buffers(CommandBufferID p_cmd_buffer, uint32_t p_binding_count, const BufferID *p_buffers, const uint64_t *p_offsets, uint64_t p_dynamic_offsets) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->render_encoder);

	for (uint32_t i = 0; i < p_binding_count; i++) {
		WGBuffer *buf = (WGBuffer *)(p_buffers[i].id);
		if (buf) {
			uint64_t offset = p_offsets[i];
			if (buf->is_dynamic()) {
				uint64_t frame_idx = p_dynamic_offsets & 0x3;
				p_dynamic_offsets >>= 2;
				offset += frame_idx * buf->per_frame_size;
			}
			// Skip redundant SetVertexBuffer calls.
			if (i < WGCommandBuffer::RenderState::MAX_VERTEX_BINDINGS &&
					cmd->render_state.current_vertex_buffers[i] == buf->handle &&
					cmd->render_state.current_vertex_offsets[i] == offset) {
				continue;
			}
			wgpuRenderPassEncoderSetVertexBuffer(cmd->render_encoder, i, buf->handle, offset, WGPU_WHOLE_SIZE);
			perf.set_vertex_buffer_calls++;
			if (i < WGCommandBuffer::RenderState::MAX_VERTEX_BINDINGS) {
				cmd->render_state.current_vertex_buffers[i] = buf->handle;
				cmd->render_state.current_vertex_offsets[i] = offset;
			}
		}
	}
}

void RenderingDeviceDriverWebGPU::command_render_bind_index_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, IndexBufferFormat p_format, uint64_t p_offset) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGBuffer *buf = (WGBuffer *)(p_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(buf);
	ERR_FAIL_COND(!cmd->render_encoder);

	WGPUIndexFormat format = (p_format == INDEX_BUFFER_FORMAT_UINT16) ? WGPUIndexFormat_Uint16 : WGPUIndexFormat_Uint32;

	if (cmd->render_state.current_index_buffer == buf->handle &&
			cmd->render_state.current_index_offset == p_offset &&
			cmd->render_state.current_index_format == format) {
		return; // Index buffer already bound, skip redundant call.
	}

	wgpuRenderPassEncoderSetIndexBuffer(cmd->render_encoder, buf->handle, format, p_offset, WGPU_WHOLE_SIZE);
	cmd->render_state.current_index_buffer = buf->handle;
	cmd->render_state.current_index_offset = p_offset;
	cmd->render_state.current_index_format = format;
}

void RenderingDeviceDriverWebGPU::command_render_set_blend_constants(CommandBufferID p_cmd_buffer, const Color &p_constants) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->render_encoder);

	WGPUColor color = { p_constants.r, p_constants.g, p_constants.b, p_constants.a };
	cmd->render_state.blend_constant = color;
	cmd->render_state.blend_constant_set = true;
	wgpuRenderPassEncoderSetBlendConstant(cmd->render_encoder, &color);
}

void RenderingDeviceDriverWebGPU::command_render_set_line_width(CommandBufferID p_cmd_buffer, float p_width) {
	// No-op: WebGPU doesn't support line width > 1.0.
}

// =============================================================================
// Specialization Constant Support
// =============================================================================

// SPIR-V opcodes for specialization constant handling.
static constexpr uint16_t SPV_OP_DECORATE = 71;
static constexpr uint16_t SPV_OP_SPEC_CONSTANT_TRUE = 48;
static constexpr uint16_t SPV_OP_SPEC_CONSTANT_FALSE = 49;
static constexpr uint16_t SPV_OP_SPEC_CONSTANT = 50;
static constexpr uint16_t SPV_DECORATION_SPEC_ID = 1;

static inline uint32_t _spv_read_word(const uint8_t *p_data, uint32_t p_word_index) {
	const uint8_t *p = p_data + p_word_index * 4;
	return p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24);
}

static inline void _spv_write_word(uint8_t *p_data, uint32_t p_word_index, uint32_t p_value) {
	uint8_t *p = p_data + p_word_index * 4;
	p[0] = p_value & 0xFF;
	p[1] = (p_value >> 8) & 0xFF;
	p[2] = (p_value >> 16) & 0xFF;
	p[3] = (p_value >> 24) & 0xFF;
}

// Patches SPIR-V bytecode to apply specialization constant values.
// Returns a modified copy with OpSpecConstant* values updated.
static PackedByteArray _patch_spirv_spec_constants(const PackedByteArray &p_spirv, VectorView<RDD::PipelineSpecializationConstant> p_constants) {
	if (p_constants.size() == 0 || p_spirv.size() < 20) {
		return p_spirv;
	}

	// Build a map: SpecId → value (as uint32_t).
	HashMap<uint32_t, uint32_t> spec_values;
	for (uint32_t i = 0; i < p_constants.size(); i++) {
		const RDD::PipelineSpecializationConstant &c = p_constants[i];
		uint32_t val = 0;
		switch (c.type) {
			case RDD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_BOOL:
				val = c.bool_value ? 1 : 0;
				break;
			case RDD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_INT:
				val = (uint32_t)c.int_value;
				break;
			case RDD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_FLOAT:
				memcpy(&val, &c.float_value, sizeof(float));
				break;
		}
		spec_values[c.constant_id] = val;
	}

	// First pass: scan OpDecorate for SpecId → result_id mapping.
	HashMap<uint32_t, uint32_t> spec_id_to_result_id; // SpecId → result_id
	uint32_t total_words = p_spirv.size() / 4;
	uint32_t pos = 5; // Skip SPIR-V header (5 words).
	while (pos < total_words) {
		uint32_t w0 = _spv_read_word(p_spirv.ptr(), pos);
		uint32_t wc = w0 >> 16;
		uint32_t op = w0 & 0xFFFF;
		if (wc == 0 || pos + wc > total_words) {
			break;
		}
		// OpDecorate target decoration [literal...]
		// For SpecId: OpDecorate result_id SpecId(1) literal_spec_id
		if (op == SPV_OP_DECORATE && wc >= 4) {
			uint32_t target = _spv_read_word(p_spirv.ptr(), pos + 1);
			uint32_t decoration = _spv_read_word(p_spirv.ptr(), pos + 2);
			if (decoration == SPV_DECORATION_SPEC_ID) {
				uint32_t spec_id = _spv_read_word(p_spirv.ptr(), pos + 3);
				spec_id_to_result_id[spec_id] = target;
			}
		}
		pos += wc;
	}

	// Build result_id → value map.
	HashMap<uint32_t, uint32_t> result_to_value;
	for (const KeyValue<uint32_t, uint32_t> &kv : spec_id_to_result_id) {
		if (spec_values.has(kv.key)) {
			result_to_value[kv.value] = spec_values[kv.key];
		}
	}

	if (result_to_value.is_empty()) {
		return p_spirv; // No matching spec constants to patch.
	}

	// Second pass: patch the SPIR-V.
	PackedByteArray out = p_spirv;
	pos = 5;
	while (pos < total_words) {
		uint32_t w0 = _spv_read_word(out.ptr(), pos);
		uint32_t wc = w0 >> 16;
		uint32_t op = w0 & 0xFFFF;
		if (wc == 0 || pos + wc > total_words) {
			break;
		}

		if (op == SPV_OP_SPEC_CONSTANT_TRUE || op == SPV_OP_SPEC_CONSTANT_FALSE) {
			// OpSpecConstantTrue/False: wc=3, [type_id, result_id]
			if (wc >= 3) {
				uint32_t result_id = _spv_read_word(out.ptr(), pos + 2);
				if (result_to_value.has(result_id)) {
					uint32_t val = result_to_value[result_id];
					uint16_t new_op = val ? SPV_OP_SPEC_CONSTANT_TRUE : SPV_OP_SPEC_CONSTANT_FALSE;
					_spv_write_word(out.ptrw(), pos, (wc << 16) | new_op);
				}
			}
		} else if (op == SPV_OP_SPEC_CONSTANT) {
			// OpSpecConstant: wc>=4, [type_id, result_id, value...]
			if (wc >= 4) {
				uint32_t result_id = _spv_read_word(out.ptr(), pos + 2);
				if (result_to_value.has(result_id)) {
					_spv_write_word(out.ptrw(), pos + 3, result_to_value[result_id]);
				}
			}
		}

		pos += wc;
	}

	return out;
}

// Creates a WGPUShaderModule from SPIR-V with specialization constants applied.
// Returns nullptr on failure.
WGPUShaderModule RenderingDeviceDriverWebGPU::_create_module_with_spec_constants(
		const PackedByteArray &p_spirv,
		VectorView<PipelineSpecializationConstant> p_constants,
		ShaderStage p_stage, const WGShader *p_shader) {
	PackedByteArray patched = _patch_spirv_spec_constants(p_spirv, p_constants);

	// Cached SPIR-V → WGSL via Tint (see _spv_to_wgsl_cached above).
	char *wgsl_str = _spv_to_wgsl_cached(patched.ptr(), (int)patched.size());

	if (!wgsl_str) {
		ERR_PRINT("WebGPU: SPIR-V→WGSL conversion failed for specialized shader module.");
		return nullptr;
	}

	_remap_unsupported_wgsl_storage_formats(wgsl_str);

	// FLATTEN-BA: Remove binding_array<T, N> → T (same pass as in shader_create_from_container).
	// Chrome doesn't support 'sized_binding_array'; Tint emits it for GLSL texture arrays.
	if (strstr(wgsl_str, "binding_array<")) {
		String ws(wgsl_str);
		Vector<String> binding_array_vars;
		int64_t search_from = 0;
		while (true) {
			int64_t ba_pos = ws.find(": binding_array<", search_from);
			if (ba_pos == -1) {
				break;
			}
			int64_t inner_start = ba_pos + (int64_t)strlen(": binding_array<");
			int depth = 1;
			int64_t p = inner_start;
			int64_t ws_len = (int64_t)ws.length();
			while (p < ws_len && depth > 0) {
				char32_t c = ws[p];
				if (c == '<') {
					depth++;
				} else if (c == '>') {
					depth--;
				}
				p++;
			}
			String inner = ws.substr(inner_start, p - 1 - inner_start);
			int64_t last_comma = inner.rfind(",");
			if (last_comma == -1) {
				search_from = p;
				continue;
			}
			String type_part = inner.substr(0, last_comma).strip_edges();
			{
				int64_t name_end = ba_pos;
				while (name_end > 0 && ws[name_end - 1] == ' ') {
					name_end--;
				}
				int64_t name_start = name_end;
				while (name_start > 0) {
					char32_t c = ws[name_start - 1];
					if (c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
						name_start--;
					} else {
						break;
					}
				}
				String var_name = ws.substr(name_start, name_end - name_start);
				if (!var_name.is_empty()) {
					binding_array_vars.push_back(var_name);
				}
				String new_type = ": " + type_part;
				ws = ws.substr(0, ba_pos) + new_type + ws.substr(p);
				search_from = ba_pos + (int64_t)new_type.length();
			}
		}
		for (const String &var : binding_array_vars) {
			int64_t vlen = (int64_t)var.length();
			int64_t search_pos = 0;
			while (true) {
				String needle = var + "[";
				int64_t idx_pos = ws.find(needle, search_pos);
				if (idx_pos == -1) {
					break;
				}
				if (idx_pos > 0) {
					char32_t before = ws[idx_pos - 1];
					if (before == '_' || (before >= 'a' && before <= 'z') || (before >= 'A' && before <= 'Z') || (before >= '0' && before <= '9')) {
						search_pos = idx_pos + 1;
						continue;
					}
				}
				int64_t pp = idx_pos + vlen + 1;
				int depth2 = 1;
				int64_t ws_len2 = (int64_t)ws.length();
				while (pp < ws_len2 && depth2 > 0) {
					if (ws[pp] == '[') {
						depth2++;
					} else if (ws[pp] == ']') {
						depth2--;
					}
					pp++;
				}
				ws = ws.substr(0, idx_pos) + var + ws.substr(pp);
				search_pos = idx_pos + vlen;
			}
		}
		free(wgsl_str);
		CharString cs = ws.utf8();
		wgsl_str = (char *)malloc(cs.length() + 1);
		memcpy(wgsl_str, cs.get_data(), cs.length() + 1);
	}

	_lower_storage_texture_access(wgsl_str, p_shader->storage_texture_access, nullptr, nullptr, nullptr);

	WGPUShaderSourceWGSL wgsl_source = {};
	wgsl_source.chain.sType = WGPUSType_ShaderSourceWGSL;
	wgsl_source.code = { wgsl_str, strlen(wgsl_str) };

	WGPUShaderModuleDescriptor desc = {};
	desc.nextInChain = &wgsl_source.chain;

	// Label the specialized module so the JS-side createShaderModule patch identifies it.
	static int _spec_mod_id = 0;
	int _specid = _spec_mod_id++;
	String _spec_label = "specmod#" + itos(_specid) + ":stg" + itos((int)p_stage);
	CharString _spec_label_cs = _spec_label.utf8();
	desc.label = { _spec_label_cs.get_data(), (size_t)_spec_label_cs.length() };

	uint64_t _spec_t0 = OS::get_singleton()->get_ticks_usec();
	WGPUShaderModule mod = wgpuDeviceCreateShaderModule(device, &desc);
	uint64_t _spec_dt = OS::get_singleton()->get_ticks_usec() - _spec_t0;
	if (_spec_dt > 3000) {
		print_line(vformat("[MODTIME] %s %.1fms", _spec_label, _spec_dt / 1000.0));
	}
	free(wgsl_str);

	return mod;
}

bool RenderingDeviceDriverWebGPU::_ensure_shader_modules(WGShader *p_shader) {
	ERR_FAIL_COND_V(!_ensure_shader_layout(p_shader), false);
	for (uint32_t i = 0; i < 6; i++) {
		if (p_shader->stage_modules[i] || p_shader->stage_wgsl[i].is_empty()) {
			continue;
		}
		const CharString &code = p_shader->stage_wgsl[i];
		WGPUShaderSourceWGSL source = {};
		source.chain.sType = WGPUSType_ShaderSourceWGSL;
		source.code = { code.get_data(), (size_t)code.length() };
		const CharString label = ("mod:" + p_shader->name + ":stg" + itos(i)).utf8();
		WGPUShaderModuleDescriptor descriptor = {};
		descriptor.nextInChain = &source.chain;
		descriptor.label = { label.get_data(), (size_t)label.length() };
		WGPUShaderModule module = wgpuDeviceCreateShaderModule(device, &descriptor);
		ERR_FAIL_NULL_V_MSG(module, false, "WebGPU: failed to create a shader module for " + p_shader->name);
		p_shader->stage_modules[i] = module;
		if (!p_shader->module) {
			p_shader->module = module;
		}
		p_shader->stage_wgsl[i] = CharString();
	}
	return true;
}

RDD::PipelineID RenderingDeviceDriverWebGPU::render_pipeline_create(
		ShaderID p_shader,
		VertexFormatID p_vertex_format,
		RenderPrimitive p_render_primitive,
		PipelineRasterizationState p_rasterization_state,
		PipelineMultisampleState p_multisample_state,
		PipelineDepthStencilState p_depth_stencil_state,
		PipelineColorBlendState p_blend_state,
		VectorView<int32_t> p_color_attachments,
		BitField<PipelineDynamicStateFlags> p_dynamic_state,
		RenderPassID p_render_pass,
		uint32_t p_render_subpass,
		VectorView<PipelineSpecializationConstant> p_specialization_constants) {
	_pipelines_created_total++;
	WGShader *shader = (WGShader *)(p_shader.id);
	ERR_FAIL_COND_V(!shader, PipelineID());
	ERR_FAIL_COND_V(!_ensure_shader_modules(shader), PipelineID());
	WGVertexFormat *vf = p_vertex_format.id ? (WGVertexFormat *)(p_vertex_format.id) : nullptr;
	WGRenderPass *rp = (WGRenderPass *)(p_render_pass.id);
	ERR_FAIL_COND_V(!rp, PipelineID());
	ERR_FAIL_COND_V(p_render_subpass >= (uint32_t)rp->subpasses.size(), PipelineID());
	const WGRenderPass::SubpassInfo &subpass = rp->subpasses[p_render_subpass];

	// --- Specialization constants ---
	// If the base shader modules were compiled with WGSL override declarations
	// (spirv_to_wgsl_with_overrides), we can pass specialization values as
	// pipeline constants instead of creating specialized shader modules.
	// This eliminates all runtime SPIR-V patching and Tint conversion.
	WGPUShaderModule vertex_module = shader->stage_modules[SHADER_STAGE_VERTEX];
	WGPUShaderModule fragment_module = shader->stage_modules[SHADER_STAGE_FRAGMENT];
	WGPUShaderModule specialized_vertex = nullptr;
	WGPUShaderModule specialized_fragment = nullptr;

	// Build per-stage WGPUConstantEntry arrays from specialization constants.
	// WebGPU requires that every constant key passed to a stage actually exists
	// as an @id(N) override in that stage's module — unlike Vulkan which silently
	// ignores unknown spec constant IDs. So we filter by stage_override_ids.
	LocalVector<WGPUConstantEntry> vertex_constants;
	LocalVector<WGPUConstantEntry> frag_constants;
	LocalVector<CharString> constant_key_storage; // keep key strings alive
	bool use_override_path = shader->has_override_declarations;
	if (p_specialization_constants.size() > 0) {
		if (use_override_path) {
			// Override path: pass constants at pipeline creation, reuse base modules.
			const HashSet<uint32_t> &vtx_ids = shader->stage_override_ids[SHADER_STAGE_VERTEX];
			const HashSet<uint32_t> &frg_ids = shader->stage_override_ids[SHADER_STAGE_FRAGMENT];
			for (uint32_t i = 0; i < p_specialization_constants.size(); i++) {
				const PipelineSpecializationConstant &sc = p_specialization_constants[i];
				bool in_vtx = vtx_ids.has(sc.constant_id);
				bool in_frg = frg_ids.has(sc.constant_id);
				if (!in_vtx && !in_frg) {
					continue; // This constant ID doesn't exist in any stage's WGSL.
				}
				WGPUConstantEntry entry = {};
				String key_str = itos(sc.constant_id);
				CharString key_cs = key_str.utf8();
				constant_key_storage.push_back(key_cs);
				entry.key = { constant_key_storage[constant_key_storage.size() - 1].get_data(), WGPU_STRLEN };
				switch (sc.type) {
					case PIPELINE_SPECIALIZATION_CONSTANT_TYPE_BOOL:
						entry.value = sc.bool_value ? 1.0 : 0.0;
						break;
					case PIPELINE_SPECIALIZATION_CONSTANT_TYPE_INT:
						entry.value = (double)sc.int_value;
						break;
					case PIPELINE_SPECIALIZATION_CONSTANT_TYPE_FLOAT:
						entry.value = (double)sc.float_value;
						break;
				}
				if (in_vtx) {
					vertex_constants.push_back(entry);
				}
				if (in_frg) {
					frag_constants.push_back(entry);
				}
			}
		} else {
			// Legacy path: patch SPIR-V and create specialized modules via Tint.
			if (!shader->stage_spirv[SHADER_STAGE_VERTEX].is_empty()) {
				specialized_vertex = _create_module_with_spec_constants(
						shader->stage_spirv[SHADER_STAGE_VERTEX], p_specialization_constants, SHADER_STAGE_VERTEX, shader);
				if (specialized_vertex) {
					vertex_module = specialized_vertex;
				}
			}
			if (!shader->stage_spirv[SHADER_STAGE_FRAGMENT].is_empty()) {
				specialized_fragment = _create_module_with_spec_constants(
						shader->stage_spirv[SHADER_STAGE_FRAGMENT], p_specialization_constants, SHADER_STAGE_FRAGMENT, shader);
				if (specialized_fragment) {
					fragment_module = specialized_fragment;
				}
			}
		}
	}

	// --- Vertex state ---
	LocalVector<WGPUVertexBufferLayout> vb_layouts;
	LocalVector<WGPUVertexAttribute> vb_attrs;
	if (vf && !vf->attributes.is_empty()) {
		// Group attributes by binding, counting totals first.
		HashMap<uint32_t, uint32_t> binding_attr_count;
		for (const WGVertexFormat::Attribute &a : vf->attributes) {
			binding_attr_count[a.binding]++;
		}
		uint32_t total_attrs = vf->attributes.size();
		vb_attrs.resize(total_attrs); // Pre-allocate — no reallocation after this.

		// Determine start index per binding.
		HashMap<uint32_t, uint32_t> binding_start;
		uint32_t pos = 0;
		for (uint32_t b = 0; b < vf->bindings.size(); b++) {
			if (binding_attr_count.has(b)) {
				binding_start[b] = pos;
				pos += binding_attr_count[b];
			}
		}

		// Fill attrs per binding.
		HashMap<uint32_t, uint32_t> fill_pos;
		for (const WGVertexFormat::Attribute &a : vf->attributes) {
			uint32_t idx = binding_start[a.binding] + (fill_pos.has(a.binding) ? fill_pos[a.binding]++ : (fill_pos[a.binding] = 1, 0));
			vb_attrs[idx].format = a.format;
			vb_attrs[idx].offset = a.offset;
			vb_attrs[idx].shaderLocation = a.location;
		}

		// (debug removed)

		// Build layouts (one per binding that has attributes).
		for (uint32_t b = 0; b < vf->bindings.size(); b++) {
			if (!binding_attr_count.has(b)) {
				continue;
			}
			WGPUVertexBufferLayout layout = {};
			layout.arrayStride = vf->bindings[b].stride;
			layout.stepMode = vf->bindings[b].step_mode;
			layout.attributeCount = binding_attr_count[b];
			layout.attributes = vb_attrs.ptr() + binding_start[b];
			vb_layouts.push_back(layout);
		}
	}

	WGPUVertexState vertex_state = {};
	vertex_state.module = vertex_module;
	vertex_state.entryPoint = { "main", WGPU_STRLEN };
	vertex_state.bufferCount = vb_layouts.size();
	vertex_state.buffers = vb_layouts.ptr();
	if (use_override_path && !vertex_constants.is_empty()) {
		vertex_state.constantCount = vertex_constants.size();
		vertex_state.constants = vertex_constants.ptr();
	}

	// --- Primitive state ---
	WGPUPrimitiveState primitive = {};
	bool is_strip = false;
	switch (p_render_primitive) {
		case RENDER_PRIMITIVE_POINTS:
			primitive.topology = WGPUPrimitiveTopology_PointList;
			break;
		case RENDER_PRIMITIVE_LINES:
		case RENDER_PRIMITIVE_LINES_WITH_ADJACENCY:
			primitive.topology = WGPUPrimitiveTopology_LineList;
			break;
		case RENDER_PRIMITIVE_LINESTRIPS:
		case RENDER_PRIMITIVE_LINESTRIPS_WITH_ADJACENCY:
			primitive.topology = WGPUPrimitiveTopology_LineStrip;
			is_strip = true;
			break;
		case RENDER_PRIMITIVE_TRIANGLES:
		case RENDER_PRIMITIVE_TRIANGLES_WITH_ADJACENCY:
			primitive.topology = WGPUPrimitiveTopology_TriangleList;
			break;
		case RENDER_PRIMITIVE_TRIANGLE_STRIPS:
		case RENDER_PRIMITIVE_TRIANGLE_STRIPS_WITH_AJACENCY:
		case RENDER_PRIMITIVE_TRIANGLE_STRIPS_WITH_RESTART_INDEX:
			primitive.topology = WGPUPrimitiveTopology_TriangleStrip;
			is_strip = true;
			break;
		default:
			primitive.topology = WGPUPrimitiveTopology_TriangleList;
			break;
	}
	if (is_strip) {
		primitive.stripIndexFormat = WGPUIndexFormat_Uint32;
	}
	switch (p_rasterization_state.cull_mode) {
		case POLYGON_CULL_FRONT:
			primitive.cullMode = WGPUCullMode_Front;
			break;
		case POLYGON_CULL_BACK:
			primitive.cullMode = WGPUCullMode_Back;
			break;
		default:
			primitive.cullMode = WGPUCullMode_None;
			break;
	}
	// Depth clamp, which needs the depth-clip-control feature. The clustered
	// renderer's cluster builder depends on it: a light volume that crosses the near
	// plane must still rasterize its full screen extent, and clipping it instead
	// leaves geometry that covers far more of the screen than the light does, so the
	// light gets marked into clusters it never reaches.
	if (p_rasterization_state.enable_depth_clamp) {
		if (depth_clip_control_supported) {
			primitive.unclippedDepth = true;
		} else {
			WARN_PRINT_ONCE("WebGPU: depth-clip-control not available — depth clamp is ignored, which over-marks light clusters.");
		}
	}
	primitive.frontFace = (p_rasterization_state.front_face == POLYGON_FRONT_FACE_CLOCKWISE)
			? WGPUFrontFace_CW
			: WGPUFrontFace_CCW;

	// --- Multisample state ---
	WGPUMultisampleState multisample = {};
	// Clamped the same way the attachment textures are, or the pipeline's sample
	// count would not match the framebuffer it renders into.
	multisample.count = _wgpu_sample_count((uint32_t)p_multisample_state.sample_count);
	multisample.mask = 0xFFFFFFFFu;
	multisample.alphaToCoverageEnabled = p_multisample_state.enable_alpha_to_coverage;

	// --- Depth/stencil helpers ---
	auto map_compare = [](CompareOperator op) -> WGPUCompareFunction {
		switch (op) {
			case COMPARE_OP_NEVER:
				return WGPUCompareFunction_Never;
			case COMPARE_OP_LESS:
				return WGPUCompareFunction_Less;
			case COMPARE_OP_EQUAL:
				return WGPUCompareFunction_Equal;
			case COMPARE_OP_LESS_OR_EQUAL:
				return WGPUCompareFunction_LessEqual;
			case COMPARE_OP_GREATER:
				return WGPUCompareFunction_Greater;
			case COMPARE_OP_NOT_EQUAL:
				return WGPUCompareFunction_NotEqual;
			case COMPARE_OP_GREATER_OR_EQUAL:
				return WGPUCompareFunction_GreaterEqual;
			default:
				return WGPUCompareFunction_Always;
		}
	};
	auto map_stencil_op = [](StencilOperation op) -> WGPUStencilOperation {
		switch (op) {
			case STENCIL_OP_KEEP:
				return WGPUStencilOperation_Keep;
			case STENCIL_OP_ZERO:
				return WGPUStencilOperation_Zero;
			case STENCIL_OP_REPLACE:
				return WGPUStencilOperation_Replace;
			case STENCIL_OP_INCREMENT_AND_CLAMP:
				return WGPUStencilOperation_IncrementClamp;
			case STENCIL_OP_DECREMENT_AND_CLAMP:
				return WGPUStencilOperation_DecrementClamp;
			case STENCIL_OP_INVERT:
				return WGPUStencilOperation_Invert;
			case STENCIL_OP_INCREMENT_AND_WRAP:
				return WGPUStencilOperation_IncrementWrap;
			case STENCIL_OP_DECREMENT_AND_WRAP:
				return WGPUStencilOperation_DecrementWrap;
			default:
				return WGPUStencilOperation_Keep;
		}
	};

	// --- Depth/stencil state ---
	WGPUDepthStencilState ds = {};
	WGPUDepthStencilState *ds_ptr = nullptr;
	if ((int32_t)subpass.depth_stencil_reference.attachment != ATTACHMENT_UNUSED) {
		uint32_t ds_att = (uint32_t)subpass.depth_stencil_reference.attachment;
		ds.format = (ds_att < (uint32_t)rp->attachments.size())
				? _data_format_to_wgpu(rp->attachments[ds_att].format)
				: WGPUTextureFormat_Depth24Plus;

		ds.depthWriteEnabled = p_depth_stencil_state.enable_depth_write
				? WGPUOptionalBool_True
				: WGPUOptionalBool_False;
		ds.depthCompare = p_depth_stencil_state.enable_depth_test
				? map_compare(p_depth_stencil_state.depth_compare_operator)
				: WGPUCompareFunction_Always;

		// A stencil material also gets pipelines for depth-only passes (shadows, probes).
		// Vulkan and Metal ignore stencil state without a stencil aspect; WebGPU rejects
		// the pipeline, so drop it the same way.
		if (p_depth_stencil_state.enable_stencil && has_stencil_wgpu(ds.format)) {
			ds.stencilFront.compare = map_compare(p_depth_stencil_state.front_op.compare);
			ds.stencilFront.failOp = map_stencil_op(p_depth_stencil_state.front_op.fail);
			ds.stencilFront.depthFailOp = map_stencil_op(p_depth_stencil_state.front_op.depth_fail);
			ds.stencilFront.passOp = map_stencil_op(p_depth_stencil_state.front_op.pass);
			ds.stencilBack.compare = map_compare(p_depth_stencil_state.back_op.compare);
			ds.stencilBack.failOp = map_stencil_op(p_depth_stencil_state.back_op.fail);
			ds.stencilBack.depthFailOp = map_stencil_op(p_depth_stencil_state.back_op.depth_fail);
			ds.stencilBack.passOp = map_stencil_op(p_depth_stencil_state.back_op.pass);
			ds.stencilReadMask = p_depth_stencil_state.front_op.compare_mask;
			ds.stencilWriteMask = p_depth_stencil_state.front_op.write_mask;
			if (p_depth_stencil_state.front_op.compare_mask != p_depth_stencil_state.back_op.compare_mask ||
					p_depth_stencil_state.front_op.write_mask != p_depth_stencil_state.back_op.write_mask) {
				WARN_PRINT_ONCE("WebGPU: Front and back stencil masks differ, but WebGPU only supports a single mask pair. Back-face masks will be ignored (front-face masks used for both).");
			}
		} else {
			ds.stencilFront = { WGPUCompareFunction_Always, WGPUStencilOperation_Keep, WGPUStencilOperation_Keep, WGPUStencilOperation_Keep };
			ds.stencilBack = { WGPUCompareFunction_Always, WGPUStencilOperation_Keep, WGPUStencilOperation_Keep, WGPUStencilOperation_Keep };
			ds.stencilReadMask = 0xFF;
			ds.stencilWriteMask = 0xFF;
		}
		if (p_rasterization_state.depth_bias_enabled) {
			ds.depthBias = (int32_t)p_rasterization_state.depth_bias_constant_factor;
			ds.depthBiasSlopeScale = p_rasterization_state.depth_bias_slope_factor;
			ds.depthBiasClamp = p_rasterization_state.depth_bias_clamp;
		}
		ds_ptr = &ds;
	}

	// --- Blend factor/op helpers ---
	auto blend_factor = [](BlendFactor f) -> WGPUBlendFactor {
		switch (f) {
			case BLEND_FACTOR_ZERO:
				return WGPUBlendFactor_Zero;
			case BLEND_FACTOR_ONE:
				return WGPUBlendFactor_One;
			case BLEND_FACTOR_SRC_COLOR:
				return WGPUBlendFactor_Src;
			case BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
				return WGPUBlendFactor_OneMinusSrc;
			case BLEND_FACTOR_DST_COLOR:
				return WGPUBlendFactor_Dst;
			case BLEND_FACTOR_ONE_MINUS_DST_COLOR:
				return WGPUBlendFactor_OneMinusDst;
			case BLEND_FACTOR_SRC_ALPHA:
				return WGPUBlendFactor_SrcAlpha;
			case BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
				return WGPUBlendFactor_OneMinusSrcAlpha;
			case BLEND_FACTOR_DST_ALPHA:
				return WGPUBlendFactor_DstAlpha;
			case BLEND_FACTOR_ONE_MINUS_DST_ALPHA:
				return WGPUBlendFactor_OneMinusDstAlpha;
			case BLEND_FACTOR_CONSTANT_COLOR:
				return WGPUBlendFactor_Constant;
			case BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR:
				return WGPUBlendFactor_OneMinusConstant;
			case BLEND_FACTOR_CONSTANT_ALPHA:
				return WGPUBlendFactor_Constant;
			case BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA:
				return WGPUBlendFactor_OneMinusConstant;
			case BLEND_FACTOR_SRC_ALPHA_SATURATE:
				return WGPUBlendFactor_SrcAlphaSaturated;
			default:
				return WGPUBlendFactor_Zero;
		}
	};
	auto blend_op = [](BlendOperation op) -> WGPUBlendOperation {
		switch (op) {
			case BLEND_OP_ADD:
				return WGPUBlendOperation_Add;
			case BLEND_OP_SUBTRACT:
				return WGPUBlendOperation_Subtract;
			case BLEND_OP_REVERSE_SUBTRACT:
				return WGPUBlendOperation_ReverseSubtract;
			case BLEND_OP_MINIMUM:
				return WGPUBlendOperation_Min;
			case BLEND_OP_MAXIMUM:
				return WGPUBlendOperation_Max;
			default:
				return WGPUBlendOperation_Add;
		}
	};

	// --- Color targets (one per fragment shader @location()) ---
	uint32_t color_target_count = p_color_attachments.size();
	LocalVector<WGPUColorTargetState> color_targets;
	LocalVector<WGPUBlendState> blend_states;
	color_targets.resize(color_target_count);
	blend_states.resize(color_target_count);
	memset(color_targets.ptr(), 0, sizeof(WGPUColorTargetState) * color_target_count);
	memset(blend_states.ptr(), 0, sizeof(WGPUBlendState) * color_target_count);

	for (uint32_t i = 0; i < color_target_count; i++) {
		// Get texture format from subpass color reference i. An unused slot stays
		// Undefined, which is how the C API spells "no attachment here" - the same
		// gap command_begin_render_pass leaves by giving the slot a null view. A
		// placeholder format instead would make the pipeline claim a target the pass
		// does not have, and Dawn rejects the mismatched attachment state. The
		// clustered renderer's color pass always declares three slots (colour, then
		// specular and velocity used or not), so this is the common case there.
		WGPUTextureFormat fmt = WGPUTextureFormat_Undefined;
		if (i < (uint32_t)subpass.color_references.size()) {
			int32_t att_idx = subpass.color_references[i].attachment;
			if (att_idx != ATTACHMENT_UNUSED && (uint32_t)att_idx < (uint32_t)rp->attachments.size()) {
				const RDD::Attachment &att_desc = rp->attachments[att_idx];
				fmt = _data_format_to_wgpu(att_desc.format);
				// Mirror the R8/RG8/R16/RG16 → 32-bit promotion in texture_create() for
				// attachments that will also be used as storage textures. Canvas SDF
				// (renderer_canvas_render_rd.cpp) declares R8_UNORM + STORAGE_BIT +
				// COLOR_ATTACHMENT_BIT; the texture gets upgraded to R32Float but the
				// pipeline would otherwise still target R8Unorm → validation mismatch.
				if (att_desc.usage_flags & TEXTURE_USAGE_STORAGE_BIT) {
					fmt = _promote_storage_format(fmt);
				}
			}
		}
		if (p_color_attachments[i] == ATTACHMENT_UNUSED) {
			fmt = WGPUTextureFormat_Undefined;
		}
		color_targets[i].format = fmt;

		if (fmt == WGPUTextureFormat_Undefined) {
			// An empty slot carries no blend state and no write mask.
			color_targets[i].writeMask = WGPUColorWriteMask_None;
			continue;
		}

		// Blend state from p_blend_state.attachments[i].
		if (i < (uint32_t)p_blend_state.attachments.size()) {
			const PipelineColorBlendState::Attachment &ba = p_blend_state.attachments[i];
			WGPUColorWriteMask mask = WGPUColorWriteMask_None;
			if (ba.write_r) {
				mask |= WGPUColorWriteMask_Red;
			}
			if (ba.write_g) {
				mask |= WGPUColorWriteMask_Green;
			}
			if (ba.write_b) {
				mask |= WGPUColorWriteMask_Blue;
			}
			if (ba.write_a) {
				mask |= WGPUColorWriteMask_Alpha;
			}
			// Strip alpha writes for ALL pipelines targeting the swap chain format.
			// Chrome ignores CompositeAlphaMode_Opaque and composites alpha=0
			// against a gray/white background. The swap chain (BGRA8Unorm) is the
			// only BGRA render target — internal targets use RGBA formats.
			// Stripping alpha for blended pipelines too ensures the clear value's
			// alpha=1 is never overwritten by shader output.
			if (fmt == WGPUTextureFormat_BGRA8Unorm) {
				mask &= ~WGPUColorWriteMask_Alpha;
				static int _alpha_strip_log = 0;
				if (_alpha_strip_log < 10) {
					[[maybe_unused]] const CharString sname = (p_shader.id) ? ((WGShader *)(p_shader.id))->name.utf8() : String("?").utf8();
					WEBGPU_DIAG({ console.log('[ALPHA-STRIP] Pipeline #' + $0 + ' fmt=BGRA8Unorm mask=' + $1 + ' blend=' + $2 + ' shader=' + UTF8ToString($3)); }, _alpha_strip_log, (int)mask, ba.enable_blend ? 1 : 0, sname.get_data());
					_alpha_strip_log++;
				}
			}
			color_targets[i].writeMask = mask;
			if (ba.enable_blend) {
				// float32-blendable: if the device lacks this feature, blending on
				// float32 render targets causes GPU validation errors. Skip the
				// blend state for these targets — writes still happen (writeMask),
				// but the GPU composites without blending.
				if (!float32_blendable_supported && _is_float32_format(fmt)) {
					static int _f32_blend_skip_log = 0;
					if (_f32_blend_skip_log < 10) {
						[[maybe_unused]] const CharString sname = (p_shader.id) ? ((WGShader *)(p_shader.id))->name.utf8() : String("?").utf8();
						WEBGPU_DIAG({ console.log('[FLOAT32-BLEND-SKIP] Pipeline fmt=' + $0 + ' shader=' + UTF8ToString($1) + ' — device lacks float32-blendable, disabling blend'); }, (int)fmt, sname.get_data());
						_f32_blend_skip_log++;
					}
					// Don't set blend — leave color_targets[i].blend = nullptr.
				} else {
					blend_states[i].color = { blend_op(ba.color_blend_op), blend_factor(ba.src_color_blend_factor), blend_factor(ba.dst_color_blend_factor) };
					blend_states[i].alpha = { blend_op(ba.alpha_blend_op), blend_factor(ba.src_alpha_blend_factor), blend_factor(ba.dst_alpha_blend_factor) };
					color_targets[i].blend = &blend_states[i];
				}
			}
		} else {
			color_targets[i].writeMask = WGPUColorWriteMask_All;
		}
	}

	// Mirror of the dummy attachment command_begin_render_pass adds for a pass with
	// nothing attached: the pipeline has to declare the same target or its
	// attachment state will not match the pass it is bound in. Nothing is written to
	// it, so the write mask stays empty.
	const bool substituting_dummy_attachment = (color_target_count == 0) &&
			(subpass.depth_stencil_reference.attachment == RDD::AttachmentReference::UNUSED);
	if (substituting_dummy_attachment) {
		color_targets.resize(1);
		blend_states.resize(1);
		memset(color_targets.ptr(), 0, sizeof(WGPUColorTargetState));
		color_targets[0].format = DUMMY_ATTACHMENT_FORMAT;
		color_targets[0].writeMask = WGPUColorWriteMask_None;
		color_target_count = 1;
		// The stand-in attachment is single-sampled. Godot asks for a 4x variant of
		// the cluster pipeline when 3D MSAA is on, and the sample counts have to
		// agree; cluster coverage is then computed per pixel rather than per sample.
		multisample.count = 1;
	}

	// --- Fragment state ---
	WGPUFragmentState frag = {};
	frag.module = fragment_module;
	frag.entryPoint = { "main", WGPU_STRLEN };
	frag.targetCount = color_target_count;
	frag.targets = color_targets.ptr();
	if (use_override_path && !frag_constants.is_empty()) {
		frag.constantCount = frag_constants.size();
		frag.constants = frag_constants.ptr();
	}

	// --- Build and create render pipeline ---
	WGPURenderPipelineDescriptor desc = {};
	desc.layout = shader->pipeline_layout;
	desc.vertex = vertex_state;
	desc.primitive = primitive;
	desc.depthStencil = ds_ptr;
	desc.multisample = multisample;
	if (frag.module) {
		desc.fragment = &frag;
	}

	// Label the pipeline with the shader name + a monotonic id so Dawn's
	// validation error messages (and the JS-side create patch) identify it.
	static int _pcreate_id = 0;
	int _pid = _pcreate_id++;
	String _pipeline_label_str = "pipe#" + itos(_pid) + ":" + shader->name;
	CharString _pipeline_label_cs = _pipeline_label_str.utf8();
	desc.label = { _pipeline_label_cs.get_data(), WGPU_STRLEN };

	// Asynchronous creation keeps the compile off the frame: Dawn does the work on
	// its own threads and calls back, and the renderer draws with the ubershader
	// until pipeline_is_ready() says otherwise. Only used where the caller is not
	// about to block on the result.
	if (pipeline_create_async) {
		WGPipelineWrapper *pw = new WGPipelineWrapper();
		pw->type = WGPipelineWrapper::RENDER;
		pw->render_handle = nullptr;
		pw->shader = shader;
		pw->specialized_modules[SHADER_STAGE_VERTEX] = specialized_vertex;
		pw->specialized_modules[SHADER_STAGE_FRAGMENT] = specialized_fragment;
		pw->stencil_reference = p_depth_stencil_state.front_op.reference;
		pw->is_strip = is_strip;
		pw->ready = false;
		pw->pending_creations = is_strip ? 2 : 1;

		WGPUCreateRenderPipelineAsyncCallbackInfo cb = {};
		cb.mode = PIPELINE_CALLBACK_MODE;
		cb.callback = _render_pipeline_async_callback;
		cb.userdata1 = pw;
		cb.userdata2 = (void *)(uintptr_t)0; // 0 = main variant.
		_pending_async_pipeline_creations.increment();
		wgpuDeviceCreateRenderPipelineAsync(device, &desc, cb);

		if (is_strip) {
			desc.primitive.stripIndexFormat = WGPUIndexFormat_Uint16;
			WGPUCreateRenderPipelineAsyncCallbackInfo cb16 = {};
			cb16.mode = PIPELINE_CALLBACK_MODE;
			cb16.callback = _render_pipeline_async_callback;
			cb16.userdata1 = pw;
			cb16.userdata2 = (void *)(uintptr_t)1; // 1 = Uint16 strip variant.
			_pending_async_pipeline_creations.increment();
			wgpuDeviceCreateRenderPipelineAsync(device, &desc, cb16);
		}
		return PipelineID(pw);
	}

	// Stall attribution: a sync create on the device thread is a frame stall if
	// the browser compiles eagerly. Printed above a threshold so the console
	// shows where scene-switch hitches come from.
	uint64_t _create_t0 = OS::get_singleton()->get_ticks_usec();
	WGPURenderPipeline pipeline = wgpuDeviceCreateRenderPipeline(device, &desc);
	uint64_t _create_dt = OS::get_singleton()->get_ticks_usec() - _create_t0;
	if (_create_dt > 3000) {
		print_line(vformat("[PIPETIME] render-sync %s %.1fms", _pipeline_label_str, _create_dt / 1000.0));
	}
	if (!pipeline) {
		if (specialized_vertex) {
			wgpuShaderModuleRelease(specialized_vertex);
		}
		if (specialized_fragment) {
			wgpuShaderModuleRelease(specialized_fragment);
		}
		ERR_FAIL_V_MSG(PipelineID(), "WebGPU: Failed to create render pipeline.");
	}

	WGPipelineWrapper *pw = new WGPipelineWrapper();
	pw->type = WGPipelineWrapper::RENDER;
	pw->render_handle = pipeline;
	pw->shader = shader;
	pw->specialized_modules[SHADER_STAGE_VERTEX] = specialized_vertex;
	pw->specialized_modules[SHADER_STAGE_FRAGMENT] = specialized_fragment;
	pw->stencil_reference = p_depth_stencil_state.front_op.reference;
	pw->is_strip = is_strip;
	if (is_strip) {
		// Create a Uint16 variant — WebGPU bakes stripIndexFormat into the pipeline,
		// but Godot only knows the index format at bind time.
		desc.primitive.stripIndexFormat = WGPUIndexFormat_Uint16;
		pw->render_handle_u16 = wgpuDeviceCreateRenderPipeline(device, &desc);
		// Non-fatal if this fails — Uint32 variant still works for the common case.
		if (!pw->render_handle_u16) {
			WARN_PRINT_ONCE("WebGPU: failed to create Uint16 strip pipeline variant.");
		}
	}
	return PipelineID(pw);
}

// =============================================================================
// COMPUTE
// =============================================================================

void RenderingDeviceDriverWebGPU::command_bind_compute_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGPipelineWrapper *pw = (WGPipelineWrapper *)(p_pipeline.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(pw);

	// Ensure we're in a compute pass (end any active render pass).
	if (cmd->active_encoder == WGCommandBuffer::RENDER) {
		cmd->end_active_encoder();
	}
	if (cmd->active_encoder != WGCommandBuffer::COMPUTE) {
		WGPUComputePassDescriptor pass_desc = {};
		cmd->compute_encoder = wgpuCommandEncoderBeginComputePass(cmd->encoder, &pass_desc);
		cmd->active_encoder = WGCommandBuffer::COMPUTE;
		for (uint32_t i = 0; i < WGCommandBuffer::MAX_BIND_GROUPS; i++) {
			cmd->compute_uniform_sets[i] = nullptr;
			cmd->last_bound_state[i] = {};
		}
	}

	bool pipeline_ready = false;
	{
		MutexLock lock(pw->mutex);
		pipeline_ready = pw->ready;
	}
	if (!pipeline_ready) {
		// Asynchronous creation still in flight (or failed): record the wrapper as
		// current so uniform-set binding resolves against the right shader layout,
		// but leave the encoder's pipeline unset — dispatches are dropped until a
		// later bind finds the wrapper ready.
		cmd->render_state.current_pipeline = pw;
		cmd->compute_pipeline_pending = true;
		return;
	}
	cmd->compute_pipeline_pending = false;

	wgpuComputePassEncoderSetPipeline(cmd->compute_encoder, pw->compute_handle);
	cmd->render_state.current_pipeline = pw;

	// Pre-bind empty bind groups at pipeline layout gap slots.
	if (pw->shader) {
		for (uint32_t gap_idx : pw->shader->gap_bind_group_indices) {
			wgpuComputePassEncoderSetBindGroup(cmd->compute_encoder, gap_idx, empty_bind_group, 0, nullptr);
		}
	}
}

void RenderingDeviceDriverWebGPU::command_bind_compute_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->compute_encoder);

	WGShader *pipeline_shader = (WGShader *)p_shader.id;
	if (!pipeline_shader && cmd->render_state.current_pipeline) {
		pipeline_shader = cmd->render_state.current_pipeline->shader;
	}
	if (pipeline_shader) {
		ERR_FAIL_COND(!_ensure_shader_layout(pipeline_shader));
	}

	// Task 7.5: mirror the render path's dynamic offset unpacking.
	static constexpr uint32_t MAX_DYNAMIC_BUFFERS = 8;
	uint32_t dyn_shift = 0;

	for (uint32_t i = 0; i < p_set_count; i++) {
		WGUniformSet *us = (WGUniformSet *)(p_uniform_sets[i].id);
		if (us && us->handle) {
			uint32_t set_idx = p_first_set_index + i;
			WGPUBindGroup bg_to_bind = _get_compatible_bind_group(us, pipeline_shader, set_idx);

			uint32_t set_dyn_offsets[MAX_DYNAMIC_BUFFERS] = {};
			uint32_t num_dyn = us->dynamic_buffers.size();
			if (num_dyn > MAX_DYNAMIC_BUFFERS) {
				num_dyn = MAX_DYNAMIC_BUFFERS;
			}
			for (uint32_t j = 0; j < num_dyn; j++) {
				uint32_t frame_idx = (p_dynamic_offsets >> dyn_shift) & 0xFu;
				dyn_shift += 4u;
				const WGBuffer *dbuf = us->dynamic_buffers[j];
				set_dyn_offsets[j] = (uint32_t)(frame_idx * (dbuf ? dbuf->per_frame_size : 0));
			}

			const bool is_pc_merged = (pipeline_shader && pipeline_shader->push_constant_size > 0 &&
					set_idx == pipeline_shader->push_constant_bind_group &&
					pipeline_shader->merged_pc_group_layout != nullptr);

			if (is_pc_merged) {
				// Save material offsets; _flush_push_constants preserves them each dispatch.
				cmd->pc_group_material_dyn_count = num_dyn;
				for (uint32_t j = 0; j < num_dyn && j < WGCommandBuffer::MAX_PC_GROUP_MATERIAL_DYN; j++) {
					cmd->pc_group_material_dyn_offsets[j] = set_dyn_offsets[j];
				}
				if (num_dyn < MAX_DYNAMIC_BUFFERS) {
					set_dyn_offsets[num_dyn] = cmd->last_flushed_pc_offset;
					num_dyn++;
				}
				cmd->current_pc_bind_group = bg_to_bind;
				wgpuComputePassEncoderSetBindGroup(cmd->compute_encoder, set_idx, bg_to_bind, num_dyn, set_dyn_offsets);
			} else if (pipeline_shader && pipeline_shader->push_constant_size > 0 &&
					set_idx == pipeline_shader->push_constant_bind_group) {
				cmd->current_pc_bind_group = nullptr;
				cmd->pc_group_material_dyn_count = 0;
				wgpuComputePassEncoderSetBindGroup(cmd->compute_encoder, set_idx, bg_to_bind, num_dyn, num_dyn ? set_dyn_offsets : nullptr);
			} else {
				wgpuComputePassEncoderSetBindGroup(cmd->compute_encoder, set_idx, bg_to_bind, num_dyn, num_dyn ? set_dyn_offsets : nullptr);
			}
			// Save full state for mid-pass restart on ring overflow.
			if (set_idx < WGCommandBuffer::MAX_BIND_GROUPS) {
				cmd->compute_uniform_sets[set_idx] = us;
				auto &bs = cmd->last_bound_state[set_idx];
				bs.group = bg_to_bind;
				bs.dynamic_offset_count = num_dyn;
				for (uint32_t j = 0; j < num_dyn && j < WGCommandBuffer::MAX_BIND_GROUP_DYN_OFFSETS; j++) {
					bs.dynamic_offsets[j] = set_dyn_offsets[j];
				}
			}
		}
	}
}

void RenderingDeviceDriverWebGPU::command_compute_dispatch(CommandBufferID p_cmd_buffer, uint32_t p_x_groups, uint32_t p_y_groups, uint32_t p_z_groups) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_COND(!cmd->compute_encoder);

	if (cmd->compute_pipeline_pending) {
		// The bound pipeline's asynchronous creation hasn't landed — drop the
		// dispatch. Counted so silent drops are visible in the perf log.
		perf.compute_dispatches_skipped++;
		return;
	}

	_refresh_compute_shadows(cmd);

	if (cmd->render_state.current_pipeline) {
		_flush_push_constants(cmd, cmd->render_state.current_pipeline->shader);
	}

	wgpuComputePassEncoderDispatchWorkgroups(cmd->compute_encoder, p_x_groups, p_y_groups, p_z_groups);
}

void RenderingDeviceDriverWebGPU::command_compute_dispatch_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	WGBuffer *indirect = (WGBuffer *)(p_indirect_buffer.id);
	ERR_FAIL_NULL(cmd);
	ERR_FAIL_NULL(indirect);
	ERR_FAIL_COND(!cmd->compute_encoder);

	if (cmd->compute_pipeline_pending) {
		perf.compute_dispatches_skipped++;
		return;
	}

	_refresh_compute_shadows(cmd);

	if (cmd->render_state.current_pipeline) {
		_flush_push_constants(cmd, cmd->render_state.current_pipeline->shader);
	}

	wgpuComputePassEncoderDispatchWorkgroupsIndirect(cmd->compute_encoder, indirect->handle, p_offset);
}

RDD::PipelineID RenderingDeviceDriverWebGPU::compute_pipeline_create(ShaderID p_shader, VectorView<PipelineSpecializationConstant> p_specialization_constants) {
	WGShader *shader = (WGShader *)(p_shader.id);
	ERR_FAIL_COND_V(!shader, PipelineID());
	ERR_FAIL_COND_V(!_ensure_shader_modules(shader), PipelineID());
	ERR_FAIL_COND_V_MSG(!shader->stage_modules[SHADER_STAGE_COMPUTE], PipelineID(),
			"WebGPU: compute_pipeline_create called with a shader that has no compute stage.");

	// Specialization constants: override path or legacy module-patching path.
	WGPUShaderModule compute_module = shader->stage_modules[SHADER_STAGE_COMPUTE];
	WGPUShaderModule specialized_compute = nullptr;
	LocalVector<WGPUConstantEntry> compute_constants;
	LocalVector<CharString> compute_key_storage;
	bool use_override_path = shader->has_override_declarations;
	if (p_specialization_constants.size() > 0) {
		if (use_override_path) {
			const HashSet<uint32_t> &cmp_ids = shader->stage_override_ids[SHADER_STAGE_COMPUTE];
			for (uint32_t i = 0; i < p_specialization_constants.size(); i++) {
				const PipelineSpecializationConstant &sc = p_specialization_constants[i];
				if (!cmp_ids.has(sc.constant_id)) {
					continue; // This constant ID doesn't exist in the compute stage's WGSL.
				}
				WGPUConstantEntry entry = {};
				String key_str = itos(sc.constant_id);
				CharString key_cs = key_str.utf8();
				compute_key_storage.push_back(key_cs);
				entry.key = { compute_key_storage[compute_key_storage.size() - 1].get_data(), WGPU_STRLEN };
				switch (sc.type) {
					case PIPELINE_SPECIALIZATION_CONSTANT_TYPE_BOOL:
						entry.value = sc.bool_value ? 1.0 : 0.0;
						break;
					case PIPELINE_SPECIALIZATION_CONSTANT_TYPE_INT:
						entry.value = (double)sc.int_value;
						break;
					case PIPELINE_SPECIALIZATION_CONSTANT_TYPE_FLOAT:
						entry.value = (double)sc.float_value;
						break;
				}
				compute_constants.push_back(entry);
			}
		} else if (!shader->stage_spirv[SHADER_STAGE_COMPUTE].is_empty()) {
			specialized_compute = _create_module_with_spec_constants(
					shader->stage_spirv[SHADER_STAGE_COMPUTE], p_specialization_constants, SHADER_STAGE_COMPUTE, shader);
			if (specialized_compute) {
				compute_module = specialized_compute;
			}
		}
	}

	WGPUComputePipelineDescriptor desc = {};
	desc.layout = shader->pipeline_layout;
	desc.compute.module = compute_module;
	desc.compute.entryPoint = { "main", WGPU_STRLEN };
	if (use_override_path && !compute_constants.is_empty()) {
		desc.compute.constantCount = compute_constants.size();
		desc.compute.constants = compute_constants.ptr();
	}

	// Asynchronous creation (mirrors render_pipeline_create): Dawn compiles on
	// its own threads and the callback readies the wrapper; until then binds
	// leave the encoder's pipeline unset and dispatches are dropped. Only used
	// where the caller tolerates the pipeline arriving a few frames late
	// (PipelineDeferredRD's compute path — particles, effects).
	if (pipeline_create_async) {
		WGPipelineWrapper *pw = new WGPipelineWrapper();
		pw->type = WGPipelineWrapper::COMPUTE;
		pw->compute_handle = nullptr;
		pw->shader = shader;
		pw->specialized_modules[SHADER_STAGE_COMPUTE] = specialized_compute;
		pw->ready = false;
		pw->pending_creations = 1;

		WGPUCreateComputePipelineAsyncCallbackInfo cb = {};
		cb.mode = PIPELINE_CALLBACK_MODE;
		cb.callback = _compute_pipeline_async_callback;
		cb.userdata1 = pw;
		_pending_async_pipeline_creations.increment();
		wgpuDeviceCreateComputePipelineAsync(device, &desc, cb);
		return PipelineID(pw);
	}

	uint64_t _ccreate_t0 = OS::get_singleton()->get_ticks_usec();
	WGPUComputePipeline pipeline = wgpuDeviceCreateComputePipeline(device, &desc);
	uint64_t _ccreate_dt = OS::get_singleton()->get_ticks_usec() - _ccreate_t0;
	if (_ccreate_dt > 3000) {
		print_line(vformat("[PIPETIME] compute-sync %s %.1fms", shader->name, _ccreate_dt / 1000.0));
	}
	if (!pipeline) {
		if (specialized_compute) {
			wgpuShaderModuleRelease(specialized_compute);
		}
		ERR_FAIL_V_MSG(PipelineID(), "WebGPU: Failed to create compute pipeline.");
	}

	WGPipelineWrapper *pw = new WGPipelineWrapper();
	pw->type = WGPipelineWrapper::COMPUTE;
	pw->compute_handle = pipeline;
	pw->shader = shader;
	pw->specialized_modules[SHADER_STAGE_COMPUTE] = specialized_compute;
	return PipelineID(pw);
}

// =============================================================================
// QUERIES
// =============================================================================

RDD::QueryPoolID RenderingDeviceDriverWebGPU::timestamp_query_pool_create(uint32_t p_query_count) {
	WGQueryPool *pool = new WGQueryPool();
	pool->count = p_query_count;
	pool->cpu_results = (uint64_t *)memalloc(sizeof(uint64_t) * p_query_count);
	memset(pool->cpu_results, 0, sizeof(uint64_t) * p_query_count);

	if (!timestamp_supported) {
		// No hardware timestamp support — return a dummy pool that returns zeros.
		pool->is_real = false;
		return QueryPoolID(pool);
	}

	// Create query set.
	WGPUQuerySetDescriptor qs_desc = {};
	qs_desc.type = WGPUQueryType_Timestamp;
	qs_desc.count = p_query_count;
	pool->handle = wgpuDeviceCreateQuerySet(device, &qs_desc);
	if (!pool->handle) {
		WARN_PRINT("WebGPU: Failed to create timestamp query set, falling back to dummy timestamps.");
		pool->is_real = false;
		return QueryPoolID(pool);
	}

	// Create resolve buffer (GPU-side, receives resolved query results).
	uint64_t buf_size = sizeof(uint64_t) * p_query_count;
	{
		WGPUBufferDescriptor bd = {};
		bd.size = buf_size;
		bd.usage = WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc;
		pool->resolve_buffer = wgpuDeviceCreateBuffer(device, &bd);
	}

	// Create readback buffer (CPU-readable staging buffer).
	{
		WGPUBufferDescriptor bd = {};
		bd.size = buf_size;
		bd.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
		pool->readback_buffer = wgpuDeviceCreateBuffer(device, &bd);
	}

	if (!pool->resolve_buffer || !pool->readback_buffer) {
		WARN_PRINT("WebGPU: Failed to create timestamp resolve/readback buffers.");
		if (pool->handle) {
			wgpuQuerySetRelease(pool->handle);
			pool->handle = nullptr;
		}
		if (pool->resolve_buffer) {
			wgpuBufferRelease(pool->resolve_buffer);
			pool->resolve_buffer = nullptr;
		}
		if (pool->readback_buffer) {
			wgpuBufferRelease(pool->readback_buffer);
			pool->readback_buffer = nullptr;
		}
		pool->is_real = false;
		return QueryPoolID(pool);
	}

	pool->is_real = true;
	return QueryPoolID(pool);
}

void RenderingDeviceDriverWebGPU::timestamp_query_pool_free(QueryPoolID p_pool_id) {
	WGQueryPool *pool = (WGQueryPool *)(p_pool_id.id);
	if (!pool) {
		return;
	}

#ifndef __EMSCRIPTEN__
	if (pool->readback_pending) {
		_wait_for_map(pool->map_future);
	}
#endif

	// If an async readback callback is in flight, mark freed and let
	// the callback handle cleanup (use-after-free prevention).
	if (pool->readback_pending) {
		pool->freed = true;
		return;
	}

	if (pool->handle) {
		wgpuQuerySetRelease(pool->handle);
	}
	if (pool->resolve_buffer) {
		wgpuBufferRelease(pool->resolve_buffer);
	}
	if (pool->readback_buffer) {
		wgpuBufferRelease(pool->readback_buffer);
	}
	if (pool->cpu_results) {
		memfree(pool->cpu_results);
	}
	delete pool;
}

void RenderingDeviceDriverWebGPU::timestamp_query_pool_get_results(QueryPoolID p_pool_id, uint32_t p_query_count, uint64_t *r_results) {
	WGQueryPool *pool = (WGQueryPool *)(p_pool_id.id);
	if (!pool || !pool->is_real) {
		memset(r_results, 0, sizeof(uint64_t) * p_query_count);
		return;
	}

#ifndef __EMSCRIPTEN__
	// RD already waited for this frame's GPU work. Deliver its map callback
	// before reading the CPU copy, rather than racing a spontaneous callback
	// or returning the previous (initially zero) query results indefinitely.
	if (pool->readback_pending) {
		_wait_for_map(pool->map_future);
	}
#endif

	// Copy from the CPU shadow buffer (populated by the async readback callback).
	uint32_t copy_count = MIN(p_query_count, pool->count);
	memcpy(r_results, pool->cpu_results, sizeof(uint64_t) * copy_count);
	if (p_query_count > copy_count) {
		memset(r_results + copy_count, 0, sizeof(uint64_t) * (p_query_count - copy_count));
	}
}

uint64_t RenderingDeviceDriverWebGPU::timestamp_query_result_to_time(uint64_t p_result) {
	return p_result; // WebGPU timestamps are already in nanoseconds.
}

void RenderingDeviceDriverWebGPU::command_timestamp_query_pool_reset(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_query_count) {
	// No-op: WebGPU query sets don't need reset. Resolve happens in command_buffer_end().
}

// Forward declared at the top of the file; defined here.
static void _timestamp_readback_callback(WGPUMapAsyncStatus p_status, WGPUStringView p_message, void *p_userdata1, void *p_userdata2) {
	WGQueryPool *pool = (WGQueryPool *)p_userdata1;
	if (!pool) {
		return;
	}

	// Pool was freed while this async readback was in flight — clean up.
	if (pool->freed) {
		if (pool->readback_buffer) {
			if (p_status == WGPUMapAsyncStatus_Success) {
				wgpuBufferUnmap(pool->readback_buffer);
			}
			wgpuBufferRelease(pool->readback_buffer);
		}
		if (pool->resolve_buffer) {
			wgpuBufferRelease(pool->resolve_buffer);
		}
		if (pool->handle) {
			wgpuQuerySetRelease(pool->handle);
		}
		if (pool->cpu_results) {
			memfree(pool->cpu_results);
		}
		delete pool;
		return;
	}

	// Stale callback from a cancelled/superseded mapAsync — ignore.
	uint32_t cb_generation = (uint32_t)(uintptr_t)p_userdata2;
	if (cb_generation != pool->map_generation) {
		if (p_status == WGPUMapAsyncStatus_Success) {
			wgpuBufferUnmap(pool->readback_buffer);
		}
		return;
	}

	if (p_status == WGPUMapAsyncStatus_Success) {
		const void *data = wgpuBufferGetConstMappedRange(pool->readback_buffer, 0, sizeof(uint64_t) * pool->count);
		if (data) {
			memcpy(pool->cpu_results, data, sizeof(uint64_t) * pool->count);
		}
		wgpuBufferUnmap(pool->readback_buffer);
		pool->readback_pending = false;
	}
#ifndef __EMSCRIPTEN__
	// A native waiter has now delivered this callback, even on failure. It
	// must not defer pool destruction to a callback that has already run.
	pool->readback_pending = false;
#else
	// On browser failure/abort, command_buffer_end() handles re-issue.
#endif
}

void RenderingDeviceDriverWebGPU::command_timestamp_write(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_index) {
	WGQueryPool *pool = (WGQueryPool *)(p_pool_id.id);
	if (!pool || !pool->is_real || p_index >= pool->count) {
		return;
	}

	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);

	// Standalone WriteTimestamp is a Dawn unsafe extension, even when the
	// standard TimestampQuery feature is enabled. Pass-boundary timestamp
	// writes are supported without unsafe toggles.
	cmd->end_active_encoder();

	WGPUPassTimestampWrites timestamp_writes = {};
	timestamp_writes.querySet = pool->handle;
	timestamp_writes.beginningOfPassWriteIndex = p_index;
	timestamp_writes.endOfPassWriteIndex = WGPU_QUERY_SET_INDEX_UNDEFINED;
	// Metal can leave counters at zero for an empty compute pass. A 1x1
	// attachment clear supplies real GPU work without compiling a pipeline.
	WGPURenderPassColorAttachment attachment = {};
	attachment.view = _get_dummy_attachment_view(1, 1);
	attachment.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
	attachment.loadOp = WGPULoadOp_Clear;
	attachment.storeOp = WGPUStoreOp_Discard;
	WGPURenderPassDescriptor pass_desc = {};
	pass_desc.colorAttachmentCount = 1;
	pass_desc.colorAttachments = &attachment;
	pass_desc.timestampWrites = &timestamp_writes;
	WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(cmd->encoder, &pass_desc);
	wgpuRenderPassEncoderEnd(pass);
	wgpuRenderPassEncoderRelease(pass);

	// Track this pool so we resolve it in command_buffer_end.
	bool already_tracked = false;
	for (uint32_t i = 0; i < cmd->written_query_pools.size(); i++) {
		if (cmd->written_query_pools[i] == pool) {
			already_tracked = true;
			break;
		}
	}
	if (!already_tracked) {
		cmd->written_query_pools.push_back(pool);
	}
}

// =============================================================================
// LABELS & DEBUG
// =============================================================================

void RenderingDeviceDriverWebGPU::command_begin_label(CommandBufferID p_cmd_buffer, const char *p_label_name, const Color &p_color) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);

	if (cmd->render_encoder) {
		wgpuRenderPassEncoderPushDebugGroup(cmd->render_encoder, WGPUStringView{ p_label_name, WGPU_STRLEN });
	} else if (cmd->compute_encoder) {
		wgpuComputePassEncoderPushDebugGroup(cmd->compute_encoder, WGPUStringView{ p_label_name, WGPU_STRLEN });
	} else if (cmd->encoder) {
		wgpuCommandEncoderPushDebugGroup(cmd->encoder, WGPUStringView{ p_label_name, WGPU_STRLEN });
	}
}

void RenderingDeviceDriverWebGPU::command_end_label(CommandBufferID p_cmd_buffer) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);

	if (cmd->render_encoder) {
		wgpuRenderPassEncoderPopDebugGroup(cmd->render_encoder);
	} else if (cmd->compute_encoder) {
		wgpuComputePassEncoderPopDebugGroup(cmd->compute_encoder);
	} else if (cmd->encoder) {
		wgpuCommandEncoderPopDebugGroup(cmd->encoder);
	}
}

void RenderingDeviceDriverWebGPU::command_insert_breadcrumb(CommandBufferID p_cmd_buffer, uint32_t p_data) {
	WGCommandBuffer *cmd = (WGCommandBuffer *)(p_cmd_buffer.id);
	ERR_FAIL_NULL(cmd);

	char marker[32];
	snprintf(marker, sizeof(marker), "breadcrumb_%u", p_data);

	if (cmd->render_encoder) {
		wgpuRenderPassEncoderInsertDebugMarker(cmd->render_encoder, WGPUStringView{ marker, WGPU_STRLEN });
	} else if (cmd->compute_encoder) {
		wgpuComputePassEncoderInsertDebugMarker(cmd->compute_encoder, WGPUStringView{ marker, WGPU_STRLEN });
	} else if (cmd->encoder) {
		wgpuCommandEncoderInsertDebugMarker(cmd->encoder, WGPUStringView{ marker, WGPU_STRLEN });
	}
}

// =============================================================================
// SUBMISSION
// =============================================================================

void RenderingDeviceDriverWebGPU::begin_segment(uint32_t p_frame_index, uint32_t p_frames_drawn) {
	frame_index = p_frame_index;
	frames_drawn = p_frames_drawn;
#ifndef __EMSCRIPTEN__
	if (_pending_async_pipeline_creations.get() > 0 && context_driver) {
		wgpuInstanceProcessEvents(context_driver->get_instance());
	}
#endif

	// Performance counter tracking. Opt-in (?aw3_perf) — skipping it here also
	// skips the per-frame trip into JS for the clock.
	if (perf.enabled) {
		perf.frames_since_log++;
		double now = OS::get_singleton()->get_ticks_usec() / 1000.0;

		// Report individual slow frames: the per-second average hides the stalls
		// that are actually felt.
		if (perf.last_frame_time > 0) {
			double frame_ms = now - perf.last_frame_time;
			if (frame_ms > 25.0) {
				print_line(vformat("[SLOWFRAME] %.1f ms draws=%d setbg=%d pipelines=%d",
						frame_ms,
						perf.draw_calls - perf.draw_calls_at_last_frame,
						perf.set_bind_group_calls - perf.set_bind_group_calls_at_last_frame,
						_pipelines_created_total));
			}
		}
		perf.last_frame_time = now;
		if (perf.last_log_time == 0) {
			perf.last_log_time = now;
		} else if (now - perf.last_log_time >= 1000.0) {
			double elapsed = (now - perf.last_log_time) / 1000.0;
			uint32_t fps = (uint32_t)(perf.frames_since_log / elapsed);
			uint32_t f = perf.frames_since_log > 0 ? perf.frames_since_log : 1;
			print_line(vformat("[PERF] fps=%d draws/f=%d SetBG/f=%d PC/f=%d RP/f=%d SetVB/f=%d FI/f=%d RingOF/f=%d ShadowCopy/f=%d ShadowRP/f=%d",
					fps, perf.draw_calls / f, perf.set_bind_group_calls / f,
					perf.push_constant_writes / f, perf.render_passes / f,
					perf.set_vertex_buffer_calls / f, perf.first_instance_draws / f,
					perf.ring_overflows / f, perf.shadow_copies / f, perf.shadow_pass_restarts / f));
			perf.reset();
			perf.frames_since_log = 0;
			perf.last_log_time = now;
		}

		// After any reset, so the next frame's delta starts from the right base.
		perf.draw_calls_at_last_frame = perf.draw_calls;
		perf.set_bind_group_calls_at_last_frame = perf.set_bind_group_calls;
	}

	// Reset push constant ring buffer offset and shadow buffer tracking at the start of each segment.
	push_constant_ring_offset = 0;
	push_constant_shadow_dirty_start = UINT32_MAX;
	push_constant_shadow_dirty_end = 0;
}

void RenderingDeviceDriverWebGPU::end_segment() {
	// Nothing to do.
}

// =============================================================================
// MISC
// =============================================================================

void RenderingDeviceDriverWebGPU::set_object_name(ObjectType p_type, ID p_driver_id, const String &p_name) {
	// Propagate names to Dawn so validation errors reference the Godot resource
	// (otherwise Dawn reports "[Texture (unlabeled ...)]"). CharString must live
	// until wgpuXxxSetLabel returns — Dawn copies the string internally.
	if (p_driver_id.id == 0) {
		return;
	}
	const CharString name_utf8 = p_name.utf8();
	const WGPUStringView label = { name_utf8.get_data(), WGPU_STRLEN };
	switch (p_type) {
		case OBJECT_TYPE_TEXTURE: {
			WGTexture *tex = (WGTexture *)(p_driver_id.id);
			if (tex && tex->handle) {
				wgpuTextureSetLabel(tex->handle, label);
			}
		} break;
		case OBJECT_TYPE_SAMPLER: {
			// SamplerID stores the raw WGPUSampler handle directly.
			WGPUSampler sampler = (WGPUSampler)(p_driver_id.id);
			wgpuSamplerSetLabel(sampler, label);
		} break;
		case OBJECT_TYPE_BUFFER: {
			WGBuffer *buf = (WGBuffer *)(p_driver_id.id);
			if (buf && buf->handle) {
				wgpuBufferSetLabel(buf->handle, label);
			}
		} break;
		case OBJECT_TYPE_SHADER: {
			WGShader *shader = (WGShader *)(p_driver_id.id);
			if (shader) {
				shader->name = p_name;
				for (uint32_t i = 0; i < 6; i++) {
					if (shader->stage_modules[i]) {
						wgpuShaderModuleSetLabel(shader->stage_modules[i], label);
					}
				}
			}
		} break;
		case OBJECT_TYPE_UNIFORM_SET: {
			WGUniformSet *us = (WGUniformSet *)(p_driver_id.id);
			if (us && us->handle) {
				wgpuBindGroupSetLabel(us->handle, label);
			}
		} break;
		case OBJECT_TYPE_PIPELINE: {
			WGPipelineWrapper *pw = (WGPipelineWrapper *)(p_driver_id.id);
			if (!pw) {
				break;
			}
			MutexLock lock(pw->mutex);
			if (pw->type == WGPipelineWrapper::RENDER && pw->render_handle) {
				wgpuRenderPipelineSetLabel(pw->render_handle, label);
				if (pw->render_handle_u16) {
					wgpuRenderPipelineSetLabel(pw->render_handle_u16, label);
				}
			} else if (pw->type == WGPipelineWrapper::COMPUTE && pw->compute_handle) {
				wgpuComputePipelineSetLabel(pw->compute_handle, label);
			}
		} break;
		case OBJECT_TYPE_ACCELERATION_STRUCTURE:
		case OBJECT_TYPE_RAYTRACING_PIPELINE:
			// WebGPU does not create ray tracing objects.
			break;
	}
}

uint64_t RenderingDeviceDriverWebGPU::get_resource_native_handle(DriverResource p_type, ID p_driver_id) {
	return p_driver_id.id;
}

uint64_t RenderingDeviceDriverWebGPU::get_total_memory_used() {
	return 0; // TODO: Track internally.
}

uint64_t RenderingDeviceDriverWebGPU::get_lazily_memory_used() {
	return 0;
}

uint64_t RenderingDeviceDriverWebGPU::limit_get(Limit p_limit) {
	switch (p_limit) {
		case LIMIT_MAX_BOUND_UNIFORM_SETS:
			return device_limits.maxBindGroups;
		case LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS:
			return device_limits.maxColorAttachments;
		case LIMIT_MAX_TEXTURES_PER_UNIFORM_SET:
			return device_limits.maxSampledTexturesPerShaderStage;
		case LIMIT_MAX_SAMPLERS_PER_UNIFORM_SET:
			return device_limits.maxSamplersPerShaderStage;
		case LIMIT_MAX_STORAGE_BUFFERS_PER_UNIFORM_SET:
			return device_limits.maxStorageBuffersPerShaderStage;
		case LIMIT_MAX_STORAGE_IMAGES_PER_UNIFORM_SET:
			return device_limits.maxStorageTexturesPerShaderStage;
		case LIMIT_MAX_UNIFORM_BUFFERS_PER_UNIFORM_SET:
			return device_limits.maxUniformBuffersPerShaderStage;
		case LIMIT_MAX_PUSH_CONSTANT_SIZE:
			return 128; // Emulated via ring buffer.
		case LIMIT_MAX_UNIFORM_BUFFER_SIZE:
			return device_limits.maxUniformBufferBindingSize;
		case LIMIT_MAX_TEXTURES_PER_SHADER_STAGE:
			return device_limits.maxSampledTexturesPerShaderStage;
		case LIMIT_MAX_SAMPLERS_PER_SHADER_STAGE:
			return device_limits.maxSamplersPerShaderStage;
		case LIMIT_MAX_STORAGE_BUFFERS_PER_SHADER_STAGE:
			return device_limits.maxStorageBuffersPerShaderStage;
		case LIMIT_MAX_STORAGE_IMAGES_PER_SHADER_STAGE:
			return device_limits.maxStorageTexturesPerShaderStage;
		case LIMIT_MAX_UNIFORM_BUFFERS_PER_SHADER_STAGE:
			return device_limits.maxUniformBuffersPerShaderStage;
		case LIMIT_MAX_TEXTURE_ARRAY_LAYERS:
			return device_limits.maxTextureArrayLayers;
		case LIMIT_MAX_TEXTURE_SIZE_1D:
			return device_limits.maxTextureDimension1D;
		case LIMIT_MAX_TEXTURE_SIZE_2D:
			return device_limits.maxTextureDimension2D;
		case LIMIT_MAX_TEXTURE_SIZE_3D:
			return device_limits.maxTextureDimension3D;
		case LIMIT_MAX_TEXTURE_SIZE_CUBE:
			return device_limits.maxTextureDimension2D; // Cube faces are 2D.
		case LIMIT_MAX_VERTEX_INPUT_ATTRIBUTE_OFFSET:
			return device_limits.maxVertexBufferArrayStride;
		case LIMIT_MAX_VERTEX_INPUT_ATTRIBUTES:
			return device_limits.maxVertexAttributes;
		case LIMIT_MAX_VERTEX_INPUT_BINDINGS:
			return device_limits.maxVertexBuffers;
		case LIMIT_MAX_COMPUTE_SHARED_MEMORY_SIZE:
			return device_limits.maxComputeWorkgroupStorageSize;
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_X:
			return device_limits.maxComputeWorkgroupsPerDimension;
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Y:
			return device_limits.maxComputeWorkgroupsPerDimension;
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Z:
			return device_limits.maxComputeWorkgroupsPerDimension;
		case LIMIT_MAX_COMPUTE_WORKGROUP_INVOCATIONS:
			return device_limits.maxComputeInvocationsPerWorkgroup;
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_X:
			return device_limits.maxComputeWorkgroupSizeX;
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Y:
			return device_limits.maxComputeWorkgroupSizeY;
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Z:
			return device_limits.maxComputeWorkgroupSizeZ;
		case LIMIT_MAX_SHADER_VARYINGS:
			return device_limits.maxInterStageShaderVariables;
		case LIMIT_SUBGROUP_SIZE:
			return 0; // Subgroups not available in WebGPU.
		case LIMIT_SUBGROUP_MIN_SIZE:
			return 0;
		case LIMIT_SUBGROUP_MAX_SIZE:
			return 0;
		case LIMIT_SUBGROUP_IN_SHADERS:
			return 0;
		case LIMIT_SUBGROUP_OPERATIONS:
			return 0;
		default:
			return 0;
	}
}

uint64_t RenderingDeviceDriverWebGPU::api_trait_get(ApiTrait p_trait) {
	switch (p_trait) {
		case API_TRAIT_HONORS_PIPELINE_BARRIERS:
			return 0; // No barriers in WebGPU.
		case API_TRAIT_SHADER_CHANGE_INVALIDATION:
			return SHADER_CHANGE_INVALIDATION_ALL_BOUND_UNIFORM_SETS;
		case API_TRAIT_TEXTURE_TRANSFER_ALIGNMENT:
			return 256;
		case API_TRAIT_TEXTURE_DATA_ROW_PITCH_STEP:
			return 256;
		case API_TRAIT_SECONDARY_VIEWPORT_SCISSOR:
			return 0;
		case API_TRAIT_BUFFER_CLEARS_WITH_COPY_ENGINE:
		case API_TRAIT_TEXTURE_CLEARS_WITH_COPY_ENGINE:
			return 0;
		case API_TRAIT_USE_GENERAL_IN_COPY_QUEUES:
			return 0;
		case API_TRAIT_BUFFERS_REQUIRE_TRANSITIONS:
			return 0;
		case API_TRAIT_TEXTURE_OUTPUTS_REQUIRE_CLEARS:
			return 0;
		// Force RD::texture_get_data() to route through driver->texture_get_data()
		// because the synchronous draw-graph + buffer_map path can't wait for
		// wgpuBufferMapAsync (no Asyncify, can't yield to JS during a sync C call).
		// driver->texture_get_data() handles this with a persistent staging buffer
		// + frame-deferred async map (see ASYNC BUFFER READBACK section).
		case API_TRAIT_TEXTURE_GET_DATA_VIA_DRIVER:
			return 1;
		// Skip transfer-worker paths for eligible initial texture uploads; we
		// implement texture_initialize_direct_layered using wgpuQueueWriteTexture
		// directly (no GPU staging buffer, no command encoder, no barriers).
		// Eliminates same-size wasted VRAM allocations and the queue
		// serialization that came with them.
		case API_TRAIT_TEXTURE_INITIALIZE_DIRECT_WRITE:
			return 1;
		// Use mappedAtCreation for buffer creation with initial data —
		// bypasses staging buffer + wgpuQueueWriteBuffer overhead entirely.
		case API_TRAIT_BUFFER_CREATE_MAPPED_AT_CREATION:
			return 1;
		// Cap the staging buffer pool to 16 MB. WebGPU staging blocks use
		// CPU shadow memory (memalloc), so idle blocks waste heap after
		// the loading spike. 16 MB is generous for per-frame dynamic
		// updates; overflow stalls briefly and reuses blocks.
		case API_TRAIT_STAGING_BUFFER_MAX_SIZE_MB:
			return 16;
		case API_TRAIT_UPLOAD_STAGING_FLUSH_WITH_UNMAP:
			return 1;
		case API_TRAIT_SKELETON_BUFFER_DIRECT_WRITE:
			return 1;
		case API_TRAIT_GPU_CALLS_MAIN_THREAD_ONLY:
			// Keep pipeline creation on the rendering thread on native Dawn too.
			// Godot otherwise starts hundreds of concurrent synchronous Dawn/Metal
			// compiles in its worker pool; a quit can then tear rendering state down
			// while those workers are still inside Dawn. The deferred compile queue
			// uses Dawn's asynchronous pipeline API, which is also the browser path.
			return 1;
		// Force dual-paraboloid shadows for omni lights. Cubemap shadows
		// require 6 render pass encoder cycles + 2 copy-to-atlas ops per
		// light; dual-paraboloid uses 2 passes directly into the atlas,
		// saving ~80% of shadow encoder overhead for typical scenes.
		case API_TRAIT_FORCE_OMNI_DUAL_PARABOLOID:
			return 1;
		// command_buffer_begin() creates a new encoder, and the submit released the
		// finished buffer: nothing of the submitted recording is touched again.
		case API_TRAIT_COMMAND_BUFFER_BEGIN_AFTER_SUBMIT:
			return 1;
		// Batch consecutive same-mesh shadow draws into instanced draws.
		// Reduces per-draw IPC from 2 crossings/draw to 2 crossings/batch.
		case API_TRAIT_BATCH_INSTANCE_DRAWS:
			return 1;
		// Pass instance index via firstInstance instead of push constants.
		// Eliminates per-draw SetBindGroup for push constant ring buffer.
		case API_TRAIT_FIRST_INSTANCE_INDEX:
			return 1;
		case API_TRAIT_SUPPORTED_TEXTURE_SAMPLE_COUNTS:
			return (1u << TEXTURE_SAMPLES_1) | (1u << TEXTURE_SAMPLES_4);
		default:
			return RenderingDeviceDriver::api_trait_get(p_trait);
	}
}

bool RenderingDeviceDriverWebGPU::has_feature(Features p_feature) {
	switch (p_feature) {
		case SUPPORTS_HALF_FLOAT:
			return false; // WebGPU shader-f16 extension not reliably available; avoid f16 in generated SPIR-V.
		case SUPPORTS_FRAGMENT_SHADER_WITH_ONLY_SIDE_EFFECTS:
			// A WebGPU render pass needs at least one attachment, so an attachment-less
			// pass gets a throwaway colour target substituted in (see
			// _dummy_attachment_view). Answering false instead would send the clustered
			// renderer down its SHADER_USE_ATTACHMENT path, which no other driver takes
			// and which still hands us a framebuffer with nothing attached.
			return true;
		case SUPPORTS_IMAGE_ATOMIC_32_BIT:
			return false; // WebGPU has no image atomics support.
		case SUPPORTS_MULTIVIEW:
			return false; // Not available in WebGPU.
		case SUPPORTS_ATTACHMENT_VRS:
			return false; // Not available in WebGPU.
		case SUPPORTS_METALFX_SPATIAL:
		case SUPPORTS_METALFX_TEMPORAL:
			return false; // Metal-only features.
		case SUPPORTS_BUFFER_DEVICE_ADDRESS:
			return false; // Not available in WebGPU.
		case SUPPORTS_VULKAN_MEMORY_MODEL:
			return false; // Not available in WebGPU.
		case SUPPORTS_FRAMEBUFFER_DEPTH_RESOLVE:
			return false; // Not available in WebGPU.
		case SUPPORTS_POINT_SIZE:
			return false; // Point size not controllable in WebGPU.
		default:
			return false;
	}
}

const RDD::MultiviewCapabilities &RenderingDeviceDriverWebGPU::get_multiview_capabilities() {
	return multiview_capabilities;
}

const RDD::FragmentShadingRateCapabilities &RenderingDeviceDriverWebGPU::get_fragment_shading_rate_capabilities() {
	return fsr_capabilities;
}

const RDD::FragmentDensityMapCapabilities &RenderingDeviceDriverWebGPU::get_fragment_density_map_capabilities() {
	return fdm_capabilities;
}

String RenderingDeviceDriverWebGPU::get_api_name() const {
	return "WebGPU";
}

String RenderingDeviceDriverWebGPU::get_api_version() const {
	return "1.0";
}

String RenderingDeviceDriverWebGPU::get_pipeline_cache_uuid() const {
	return "";
}

const RDD::Capabilities &RenderingDeviceDriverWebGPU::get_capabilities() const {
	return capabilities;
}

const RenderingShaderContainerFormat &RenderingDeviceDriverWebGPU::get_shader_container_format() const {
	return *shader_container_format;
}

#endif // WEBGPU_ENABLED
