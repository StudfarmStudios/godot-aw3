/**************************************************************************/
/*  gd_mono_wasm_eh.cpp                                                   */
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

// The .NET runtime pack and a game's AOT-compiled assemblies are built with the Emscripten
// that .NET ships (3.1.56 for .NET 10), not with the one that builds the engine. Landing pads
// from that compiler reach the C++ personality routine through libunwind's
// `_Unwind_CallPersonality`. Newer LLVM moved that entry point into libc++abi as
// `__gxx_wasm_personality_v0`, and the libunwind of Emscripten 6.0.12 no longer has the old
// one, so it is forwarded here. Both generations still share `__wasm_lpad_context`, which is where the
// landing pad leaves its index and LSDA and reads the selector back.
//
// `unwind_wasm.h` arrived with the new entry point, which makes it the test for needing this.
// The definition is weak so that a libunwind which does define the symbol keeps its own.

#if defined(WEB_ENABLED) && __has_include(<unwind_wasm.h>)

#include <unwind.h>

extern "C" {

_Unwind_Reason_Code __gxx_wasm_personality_v0(void *p_exception);

__attribute__((weak)) _Unwind_Reason_Code _Unwind_CallPersonality(void *p_exception) {
	return __gxx_wasm_personality_v0(p_exception);
}

} // extern "C"

#endif // WEB_ENABLED && __has_include(<unwind_wasm.h>)
