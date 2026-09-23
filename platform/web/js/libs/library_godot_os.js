/**************************************************************************/
/*  library_godot_os.js                                                   */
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

const IDHandler = {
	$IDHandler: {
		_last_id: 0,
		_references: {},

		get: function (p_id) {
			return IDHandler._references[p_id];
		},

		add: function (p_data) {
			const id = ++IDHandler._last_id;
			IDHandler._references[id] = p_data;
			return id;
		},

		remove: function (p_id) {
			delete IDHandler._references[p_id];
		},
	},
};

autoAddDeps(IDHandler, '$IDHandler');
mergeInto(LibraryManager.library, IDHandler);

const GodotImmediateLoop = {
	$GodotImmediateLoop__deps: ['$GodotRuntime', '$callUserCallback', '$runtimeKeepalivePush', '$runtimeKeepalivePop'],
	$GodotImmediateLoop: {},

	// Runs `p_cb(p_arg)` again and again from this thread's event loop, for as
	// long as it returns true, with a task boundary between calls and no timer
	// in between. setTimeout(0) is clamped to 4 ms by browsers once nested and
	// Emscripten's emscripten_set_immediate_loop posts a message form that a
	// DedicatedWorkerGlobalScope rejects; a MessageChannel — the classic
	// setImmediate polyfill — does neither. Deliberately unproxied: the loop
	// must live in the calling Worker. The callback runs under
	// callUserCallback so an unwind or exit inside it is handled, and the
	// runtime is kept alive between calls, without which Emscripten would
	// consider an unwound pthread finished and tear down its thread state.
	godot_js_immediate_loop__sig: 'vpp',
	godot_js_immediate_loop: function (p_cb, p_arg) {
		const cb = GodotRuntime.get_func(p_cb);
		const channel = new MessageChannel();
		runtimeKeepalivePush();
		channel.port1.onmessage = function () {
			callUserCallback(function () {
				if (cb(p_arg)) {
					channel.port2.postMessage(0);
				} else {
					runtimeKeepalivePop();
					channel.port1.close();
					channel.port2.close();
				}
			});
		};
		channel.port2.postMessage(0);
	},
};
autoAddDeps(GodotImmediateLoop, '$GodotImmediateLoop');
mergeInto(LibraryManager.library, GodotImmediateLoop);

const GodotConfig = {
	$GodotConfig__postset: 'Module["initConfig"] = GodotConfig.init_config;',
	$GodotConfig__deps: ['$GodotRuntime', '$getCanvasElementSize'],
	$GodotConfig: {
		canvas: null,

		// The canvas' pixel size, from whichever thread asks.
		//
		// Under PROXY_TO_PTHREAD the bitmap is transferred to the application
		// Worker, after which the element's own width/height stop tracking it and
		// keep reporting whatever they held at transfer time — for a canvas with
		// no width/height attributes, the HTML default of 300x150. Reading those
		// gives a window size the game then lays its UI out against, and an
		// input scale factor that puts clicks in the wrong place. Emscripten
		// keeps the real size in the canvas' shared block; ask it instead.
		canvasSize: function () {
			const canvas = GodotConfig.canvas;
			if (canvas.controlTransferredOffscreen) {
				return getCanvasElementSize(canvas);
			}
			return [canvas.width, canvas.height];
		},
		locale: 'en',
		canvas_resize_policy: 2, // Adaptive
		virtual_keyboard: false,
		godot_pool_size: 4,
		debug_port: null,
		on_execute: null,
		on_terminate_pid: null,
		on_exit: null,
		pid: 0,

		init_config: function (p_opts) {
			GodotConfig.canvas_resize_policy = p_opts['canvasResizePolicy'];
			GodotConfig.canvas = p_opts['canvas'];
			GodotConfig.locale = p_opts['locale'] || GodotConfig.locale;
			GodotConfig.virtual_keyboard = p_opts['virtualKeyboard'];
			GodotConfig.godot_pool_size = p_opts['godotPoolSize'];
			GodotConfig.debug_port = p_opts['debugPort'];
			GodotConfig.pid = p_opts['pid'];
			GodotConfig.on_execute = p_opts['onExecute'];
			GodotConfig.on_terminate_pid = p_opts['onTerminatePID'];
			GodotConfig.on_exit = p_opts['onExit'];
			if (p_opts['focusCanvas']) {
				GodotConfig.canvas.focus();
			}
		},

		locate_file: function (file) {
			return Module['locateFile'](file);
		},

		clear: function () {
			GodotConfig.canvas = null;
			GodotConfig.locale = 'en';
			GodotConfig.canvas_resize_policy = 2;
			GodotConfig.virtual_keyboard = false;
			GodotConfig.debug_port = null;
			GodotConfig.on_execute = null;
			GodotConfig.on_exit = null;
		},
	},

	godot_js_config_pid_get__proxy: 'sync',
	godot_js_config_pid_get__sig: 'i',
	godot_js_config_pid_get: function () {
		return GodotConfig.pid;
	},

	godot_js_config_canvas_id_get__proxy: 'sync',
	godot_js_config_canvas_id_get__sig: 'vii',
	godot_js_config_canvas_id_get: function (p_ptr, p_ptr_max) {
		GodotRuntime.stringToHeap(`#${GodotConfig.canvas.id}`, p_ptr, p_ptr_max);
	},

	godot_js_config_locale_get__proxy: 'sync',
	godot_js_config_locale_get__sig: 'vii',
	godot_js_config_locale_get: function (p_ptr, p_ptr_max) {
		GodotRuntime.stringToHeap(GodotConfig.locale, p_ptr, p_ptr_max);
	},
};

autoAddDeps(GodotConfig, '$GodotConfig');
mergeInto(LibraryManager.library, GodotConfig);

const GodotFS = {
#if WASMFS
	$GodotFS__deps: ['$FS', '$GodotRuntime'],
#else
	$GodotFS__deps: ['$FS', '$IDBFS', '$MEMFS', '$GodotRuntime'],
#endif
	$GodotFS__postset: [
		'Module["initFS"] = GodotFS.init;',
		'Module["copyToFS"] = GodotFS.copy_to_fs;',
	].join(''),
	$GodotFS: {
		// ERRNO_CODES works every odd version of emscripten, but this will break too eventually.
		ENOENT: 44,
		_idbfs: false,
		_syncing: false,
		_mount_points: [],

		is_persistent: function () {
			return GodotFS._idbfs ? 1 : 0;
		},

#if WASMFS
		// WasmFS's JS API has no mkdirTree, and its errors don't carry the
		// legacy errno shape — create each segment and let an actual failure
		// surface on the write that follows.
		mkdir_tree: function (dir) {
			let cur = '';
			dir.split('/').forEach(function (part) {
				if (part === '') {
					return;
				}
				cur += `/${part}`;
				try {
					FS.mkdir(cur);
				} catch (e) {
					// Already exists.
				}
			});
		},

		// Under WasmFS the filesystem lives inside the wasm module; there is no
		// IDBFS and nothing to sync — persistence comes from mounting each
		// persistent path on an OPFS backend, whose writes are durable as they
		// happen. _idbfs keeps its name (is_persistent reads it) but now means
		// "OPFS mounted". Without OPFS (insecure context, old browser) the
		// paths fall back to in-memory directories and persistence reports off.
		init: function (persistentPaths) {
			GodotFS._idbfs = false;
			if (!Array.isArray(persistentPaths)) {
				return Promise.reject(new Error('Persistent paths must be an array'));
			}
			GodotFS._mount_points = persistentPaths.slice();
			let backend = 0;
			try {
				if (navigator.storage && navigator.storage.getDirectory) {
					backend = Module['_wasmfs_create_opfs_backend']();
				}
			} catch (e) {
				GodotRuntime.print(`OPFS not available: ${e.message}`);
				backend = 0;
			}
			let persistent = !!backend;
			GodotFS._mount_points.forEach(function (path) {
				const idx = path.lastIndexOf('/');
				if (idx > 0) {
					GodotFS.mkdir_tree(path.slice(0, idx));
				}
				let mounted = false;
				if (backend) {
					const c_path = GodotRuntime.allocString(path);
					mounted = Module['_wasmfs_create_directory'](c_path, 0o777, backend) === 0;
					GodotRuntime.free(c_path);
				}
				if (!mounted) {
					persistent = false;
					GodotFS.mkdir_tree(path);
				}
			});
			GodotFS._idbfs = persistent;
			return Promise.resolve();
		},

		deinit: function () {
			GodotFS._mount_points = [];
			GodotFS._idbfs = false;
			GodotFS._syncing = false;
		},

		sync: function () {
			return Promise.resolve();
		},

		// Copies a buffer to the internal file system. Creating directories recursively.
		copy_to_fs: function (path, buffer) {
			const idx = path.lastIndexOf('/');
			if (idx > 0) {
				GodotFS.mkdir_tree(path.slice(0, idx));
			}
			FS.writeFile(path, new Uint8Array(buffer));
		},
#else
		reserve_file: function (p_fd, p_capacity) {
			try {
				if (!Number.isSafeInteger(p_capacity) || p_capacity < 0) {
					return 0;
				}
				const stream = FS.getStream(p_fd);
				const node = stream && stream.node;
				if (!node || !FS.isFile(node.mode) || node.stream_ops?.write !== MEMFS.stream_ops.write
						|| !ArrayBuffer.isView(node.contents)
						|| !Number.isSafeInteger(node.usedBytes) || node.usedBytes < 0
						|| node.usedBytes > node.contents.byteLength) {
					return 0;
				}
				if (node.contents.byteLength < p_capacity) {
					MEMFS.expandFileStorage(node, p_capacity);
				}
				return node.contents.byteLength >= p_capacity ? 1 : 0;
			} catch (e) {
				// Reserving is an optimization. Allocation failure leaves normal
				// incremental MEMFS growth available to the caller.
				return 0;
			}
		},

		// Initialize godot file system, setting up persistent paths.
		// Returns a promise that resolves when the FS is ready.
		// We keep track of mount_points, so that we can properly close the IDBFS
		// since emscripten is not doing it by itself. (emscripten GH#12516).
		init: function (persistentPaths) {
			GodotFS._idbfs = false;
			if (!Array.isArray(persistentPaths)) {
				return Promise.reject(new Error('Persistent paths must be an array'));
			}
			if (!persistentPaths.length) {
				return Promise.resolve();
			}
			GodotFS._mount_points = persistentPaths.slice();

			function createRecursive(dir) {
				try {
					FS.stat(dir);
				} catch (e) {
					if (e.errno !== GodotFS.ENOENT) {
						// Let mkdirTree throw in case, we cannot trust the above check.
						GodotRuntime.error(e);
					}
					FS.mkdirTree(dir);
				}
			}

			GodotFS._mount_points.forEach(function (path) {
				createRecursive(path);
				FS.mount(IDBFS, {}, path);
			});
			return new Promise(function (resolve, reject) {
				FS.syncfs(true, function (err) {
					if (err) {
						GodotFS._mount_points = [];
						GodotFS._idbfs = false;
						GodotRuntime.print(`IndexedDB not available: ${err.message}`);
					} else {
						GodotFS._idbfs = true;
					}
					resolve(err);
				});
			});
		},

		// Deinit godot file system, making sure to unmount file systems, and close IDBFS(s).
		deinit: function () {
			GodotFS._mount_points.forEach(function (path) {
				try {
					FS.unmount(path);
				} catch (e) {
					GodotRuntime.print('Already unmounted', e);
				}
				if (GodotFS._idbfs && IDBFS.dbs[path]) {
					IDBFS.dbs[path].close();
					delete IDBFS.dbs[path];
				}
			});
			GodotFS._mount_points = [];
			GodotFS._idbfs = false;
			GodotFS._syncing = false;
		},

		sync: function () {
			if (GodotFS._syncing) {
				GodotRuntime.error('Already syncing!');
				return Promise.resolve();
			}
			GodotFS._syncing = true;
			return new Promise(function (resolve, reject) {
				FS.syncfs(false, function (error) {
					if (error) {
						GodotRuntime.error(`Failed to save IDB file system: ${error.message}`);
					}
					GodotFS._syncing = false;
					resolve(error);
				});
			});
		},

		// Copies a buffer to the internal file system. Creating directories recursively.
		copy_to_fs: function (path, buffer, can_own) {
			const idx = path.lastIndexOf('/');
			let dir = '/';
			if (idx > 0) {
				dir = path.slice(0, idx);
			}
			try {
				FS.stat(dir);
			} catch (e) {
				if (e.errno !== GodotFS.ENOENT) {
					// Let mkdirTree throw in case, we cannot trust the above check.
					GodotRuntime.error(e);
				}
				FS.mkdirTree(dir);
			}
			// Emscripten 4.0.20 MEMFS accepts canOwn and retains the typed-array
			// view instead of slicing it.  The engine passes true only for a
			// fetch-backed preload that is discarded after startup.  WasmFS
			// ignores this option, so its existing copy behaviour is unchanged.
			FS.writeFile(path, new Uint8Array(buffer), { canOwn: can_own === true });
		},
#endif
	},
};
mergeInto(LibraryManager.library, GodotFS);

const GodotOS = {
	$GodotOS__deps: ['$GodotRuntime', '$GodotConfig', '$GodotFS'],
	$GodotOS__postset: [
		'Module["request_quit"] = function() { GodotOS.request_quit() };',
		'Module["force_quit"] = function(code) { _emscripten_force_exit(code ?? 1) };',
		'Module["onExit"] = GodotOS.cleanup;',
		'GodotOS._fs_sync_promise = Promise.resolve();',
	].join(''),
	$GodotOS: {
		request_quit: function () {},
		_async_cbs: [],
		_fs_sync_promise: null,

		atexit: function (p_promise_cb) {
			GodotOS._async_cbs.push(p_promise_cb);
		},

		cleanup: function (exit_code) {
			const cb = GodotConfig.on_exit;
			GodotFS.deinit();
			GodotConfig.clear();
			if (cb) {
				cb(exit_code);
			}
		},

		finish_async: function (callback) {
			GodotOS._fs_sync_promise.then(function (err) {
				const promises = [];
				GodotOS._async_cbs.forEach(function (cb) {
					promises.push(new Promise(cb));
				});
				return Promise.all(promises);
			}).then(function () {
				return GodotFS.sync(); // Final FS sync.
			}).then(function (err) {
				// Always deferred.
				setTimeout(function () {
					callback();
				}, 0);
			});
		},
	},

	godot_js_os_finish_async__proxy: 'sync',
	godot_js_os_finish_async__sig: 'vi',
	godot_js_os_finish_async: function (p_callback) {
		const func = GodotRuntime.get_func(p_callback);
		GodotOS.finish_async(func);
	},

	godot_js_os_request_quit_cb__proxy: 'sync',
	godot_js_os_request_quit_cb__sig: 'vi',
	godot_js_os_request_quit_cb: function (p_callback) {
		GodotOS.request_quit = GodotRuntime.get_func(p_callback);
	},

	godot_js_os_fs_is_persistent__proxy: 'sync',
	godot_js_os_fs_is_persistent__sig: 'i',
	godot_js_os_fs_is_persistent: function () {
		return GodotFS.is_persistent();
	},

	godot_js_os_fs_sync__proxy: 'sync',
	godot_js_os_fs_sync__sig: 'vi',
	godot_js_os_fs_sync: function (callback) {
		const func = GodotRuntime.get_func(callback);
		GodotOS._fs_sync_promise = GodotFS.sync();
		GodotOS._fs_sync_promise.then(function (err) {
			func();
		});
	},

	godot_js_os_fs_reserve__proxy: 'sync',
	godot_js_os_fs_reserve__sig: 'iii',
	godot_js_os_fs_reserve: function (p_fd, p_capacity) {
#if WASMFS
		return 0;
#else
		return GodotFS.reserve_file(p_fd, p_capacity);
#endif
	},

	godot_js_os_has_feature__proxy: 'sync',
	godot_js_os_has_feature__sig: 'ii',
	godot_js_os_has_feature: function (p_ftr) {
		const ftr = GodotRuntime.parseString(p_ftr);
		const ua = navigator.userAgent;
		if (ftr === 'web_macos') {
			return (ua.indexOf('Mac') !== -1) ? 1 : 0;
		}
		if (ftr === 'web_windows') {
			return (ua.indexOf('Windows') !== -1) ? 1 : 0;
		}
		if (ftr === 'web_android') {
			return (ua.indexOf('Android') !== -1) ? 1 : 0;
		}
		if (ftr === 'web_ios') {
			return ((ua.indexOf('iPhone') !== -1) || (ua.indexOf('iPad') !== -1) || (ua.indexOf('iPod') !== -1)) ? 1 : 0;
		}
		if (ftr === 'web_linuxbsd') {
			return ((ua.indexOf('CrOS') !== -1) || (ua.indexOf('BSD') !== -1) || (ua.indexOf('Linux') !== -1) || (ua.indexOf('X11') !== -1)) ? 1 : 0;
		}
		return 0;
	},

	godot_js_os_execute__proxy: 'sync',
	godot_js_os_execute__sig: 'ipp',
	godot_js_os_execute: function (p_path, p_args) {
		const path = GodotRuntime.parseString(p_path);
		const json_args = GodotRuntime.parseString(p_args);
		const args = JSON.parse(json_args);
		if (GodotConfig.on_execute) {
			return GodotConfig.on_execute(path, args) ?? 0;
		}
		return -1;
	},

	godot_js_os_kill__proxy: 'sync',
	godot_js_os_kill__sig: 'ii',
	godot_js_os_kill: function (p_pid) {
		if (!GodotConfig.on_terminate_pid) {
			return -1;
		}
		GodotConfig.on_terminate_pid(p_pid);
		return 0;
	},

	godot_js_os_shell_open__proxy: 'sync',
	godot_js_os_shell_open__sig: 'vi',
	godot_js_os_shell_open: function (p_uri) {
		window.open(GodotRuntime.parseString(p_uri), '_blank');
	},

	godot_js_os_hw_concurrency_get__proxy: 'sync',
	godot_js_os_hw_concurrency_get__sig: 'i',
	godot_js_os_hw_concurrency_get: function () {
		// TODO Godot core needs fixing to avoid spawning too many threads (> 24).
		const concurrency = navigator.hardwareConcurrency || 1;
		return concurrency < 2 ? concurrency : 2;
	},

	godot_js_os_thread_pool_size_get__proxy: 'sync',
	godot_js_os_thread_pool_size_get__sig: 'i',
	godot_js_os_thread_pool_size_get: function () {
		if (typeof PThread === 'undefined') {
			// Threads aren't supported, so default to `1`.
			return 1;
		}

		return GodotConfig.godot_pool_size;
	},

	godot_js_os_download_buffer__proxy: 'sync',
	godot_js_os_download_buffer__sig: 'viiii',
	godot_js_os_download_buffer: function (p_ptr, p_size, p_name, p_mime) {
		const buf = GodotRuntime.heapSlice(HEAP8, p_ptr, p_size);
		const name = GodotRuntime.parseString(p_name);
		const mime = GodotRuntime.parseString(p_mime);
		const blob = new Blob([buf], { type: mime });
		const url = window.URL.createObjectURL(blob);
		const a = document.createElement('a');
		a.href = url;
		a.download = name;
		a.style.display = 'none';
		document.body.appendChild(a);
		a.click();
		a.remove();
		window.URL.revokeObjectURL(url);
	},
};

autoAddDeps(GodotOS, '$GodotOS');
mergeInto(LibraryManager.library, GodotOS);

/*
 * Godot event listeners.
 * Keeps track of registered event listeners so it can remove them on shutdown.
 */
const GodotEventListeners = {
	$GodotEventListeners__deps: ['$GodotOS'],
	$GodotEventListeners__postset: 'GodotOS.atexit(function(resolve, reject) { GodotEventListeners.clear(); resolve(); });',
	$GodotEventListeners: {
		handlers: [],

		has: function (target, event, method, capture) {
			return GodotEventListeners.handlers.findIndex(function (e) {
				return e.target === target && e.event === event && e.method === method && e.capture === capture;
			}) !== -1;
		},

		add: function (target, event, method, capture) {
			if (GodotEventListeners.has(target, event, method, capture)) {
				return;
			}
			function Handler(p_target, p_event, p_method, p_capture) {
				this.target = p_target;
				this.event = p_event;
				this.method = p_method;
				this.capture = p_capture;
			}
			GodotEventListeners.handlers.push(new Handler(target, event, method, capture));
			target.addEventListener(event, method, capture);
		},

		clear: function () {
			GodotEventListeners.handlers.forEach(function (h) {
				h.target.removeEventListener(h.event, h.method, h.capture);
			});
			GodotEventListeners.handlers.length = 0;
		},
	},
};
mergeInto(LibraryManager.library, GodotEventListeners);

const GodotPWA = {

	$GodotPWA__deps: ['$GodotRuntime', '$GodotEventListeners'],
	$GodotPWA: {
		hasUpdate: false,

		updateState: function (cb, reg) {
			if (!reg) {
				return;
			}
			if (!reg.active) {
				return;
			}
			if (reg.waiting) {
				GodotPWA.hasUpdate = true;
				cb();
			}
			GodotEventListeners.add(reg, 'updatefound', function () {
				const installing = reg.installing;
				GodotEventListeners.add(installing, 'statechange', function () {
					if (installing.state === 'installed') {
						GodotPWA.hasUpdate = true;
						cb();
					}
				});
			});
		},
	},

	godot_js_pwa_cb__proxy: 'sync',
	godot_js_pwa_cb__sig: 'vi',
	godot_js_pwa_cb: function (p_update_cb) {
		if ('serviceWorker' in navigator) {
			try {
				const cb = GodotRuntime.get_func(p_update_cb);
				navigator.serviceWorker.getRegistration().then(GodotPWA.updateState.bind(null, cb));
			} catch (e) {
				GodotRuntime.error('Failed to assign PWA callback', e);
			}
		}
	},

	godot_js_pwa_update__proxy: 'sync',
	godot_js_pwa_update__sig: 'i',
	godot_js_pwa_update: function () {
		if ('serviceWorker' in navigator && GodotPWA.hasUpdate) {
			try {
				navigator.serviceWorker.getRegistration().then(function (reg) {
					if (!reg || !reg.waiting) {
						return;
					}
					reg.waiting.postMessage('update');
				});
			} catch (e) {
				GodotRuntime.error(e);
				return 1;
			}
			return 0;
		}
		return 1;
	},
};

autoAddDeps(GodotPWA, '$GodotPWA');
mergeInto(LibraryManager.library, GodotPWA);
