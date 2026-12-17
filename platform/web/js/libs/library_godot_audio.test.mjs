import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import test from 'node:test';
import vm from 'node:vm';

const source = await readFile(new URL('./library_godot_audio.js', import.meta.url), 'utf8');
const calls = [
	{ name: 'start', args: [16, 32, 2, 0.25, 1.5, 64, 0], pointers: [0, 1, 5] },
	{ name: 'stop', args: [16], pointers: [0] },
	{ name: 'update_pitch_scale', args: [16, 1.5], pointers: [0] },
	{ name: 'set_volumes_linear', args: [16, 128, 2, 160, 4], pointers: [0, 1, 3] },
];

function loadLibrary(isRuntimeThread) {
	const library = {};
	const memory = new ArrayBuffer(4096);
	const heap32 = new Int32Array(memory);
	const heapF32 = new Float32Array(memory);
	heapF32.set([0.125, 0.25, 0.375, 0.5, 0.625, 0.75, 0.875, 1], 64 >> 2);
	heap32.set([3, 7], 128 >> 2);
	heapF32.set([0.25, 0.5, 0.75, 1], 160 >> 2);
	const strings = new Map([[16, 'playback'], [32, 'stream']]);
	const allocations = [];
	const submitted = [];
	let nextPointer = 512;
	const runtime = {
		malloc(size) {
			const pointer = nextPointer;
			nextPointer += Math.ceil(size / 8) * 8;
			allocations.push(pointer);
			return pointer;
		},
		parseString: (pointer) => strings.get(pointer),
		allocString(value) {
			const pointer = this.malloc(value.length + 1);
			strings.set(pointer, value);
			return pointer;
		},
	};
	const context = {
		LibraryManager: { library },
		autoAddDeps() {},
		mergeInto: (target, values) => Object.assign(target, values),
		GodotRuntime: runtime,
		HEAP32: heap32,
		HEAPF32: heapF32,
		_emscripten_is_main_runtime_thread: () => Number(isRuntimeThread),
	};
	for (const call of calls) {
		context[`_godot_audio_sample_${call.name}_main`] = (...args) => submitted.push(args);
	}
	// ENVIRONMENT_IS_PTHREAD intentionally does not exist in this context.
	vm.runInNewContext(source, context);
	return { library, heap32, heapF32, strings, allocations, submitted };
}

for (const isRuntimeThread of [true, false]) {
	for (const call of calls) {
		test(`${call.name}: ${isRuntimeThread ? 'runtime thread preserves borrowed arguments' : 'pthread owns copies before asynchronous dispatch'}`, () => {
			const fixture = loadLibrary(isRuntimeThread);
			const name = `godot_audio_sample_${call.name}`;
			fixture.library[name](...call.args);
			assert.ok(fixture.library[`${name}__deps`].includes('emscripten_is_main_runtime_thread'));
			assert.equal(fixture.library[`${name}_main__proxy`], 'async');
			assert.equal(fixture.submitted.length, 1);
			const args = fixture.submitted[0];
			assert.equal(args.at(-1), Number(!isRuntimeThread));
			if (isRuntimeThread) {
				assert.deepEqual(args.slice(0, -1), call.args);
				assert.deepEqual(fixture.allocations, []);
				return;
			}
			assert.equal(fixture.allocations.length, call.pointers.length);
			for (let index = 0; index < call.args.length; index++) {
				if (call.pointers.includes(index)) {
					assert.notEqual(args[index], call.args[index]);
				} else {
					assert.equal(args[index], call.args[index]);
				}
			}
			assert.equal(fixture.strings.get(args[0]), 'playback');
			fixture.strings.set(16, 'overwritten');
			assert.equal(fixture.strings.get(args[0]), 'playback');
			if (call.name === 'start') {
				assert.equal(fixture.strings.get(args[1]), 'stream');
				const expected = [...fixture.heapF32.subarray(16, 24)];
				fixture.heapF32.fill(99, 16, 24);
				assert.deepEqual([...fixture.heapF32.subarray(args[5] >> 2, (args[5] >> 2) + 8)], expected);
			}
			if (call.name === 'set_volumes_linear') {
				fixture.heap32.fill(99, 32, 34);
				fixture.heapF32.fill(99, 40, 44);
				assert.deepEqual([...fixture.heap32.subarray(args[1] >> 2, (args[1] >> 2) + 2)], [3, 7]);
				assert.deepEqual([...fixture.heapF32.subarray(args[3] >> 2, (args[3] >> 2) + 4)], [0.25, 0.5, 0.75, 1]);
			}
		});
	}
}

// Sample driver: graph reuse, redundant parameter writes and position reporting.

const workletSource = await readFile(new URL('./audio.position.worklet.js', import.meta.url), 'utf8');
const SAMPLE_RATE = 48000;

function createAudioMock() {
	const stats = { nodes: 0, gainWrites: 0, rateWrites: 0, paramEvents: 0, gains: [], sources: [], worklets: [] };
	class Param {
		constructor(counter) {
			this.counter = counter;
			this.current = 1;
		}

		get value() {
			return this.current;
		}

		set value(value) {
			this.current = value;
			stats[this.counter]++;
		}

		setValueAtTime(value) {
			this.current = value;
			stats.paramEvents++;
		}
	}
	class Node {
		constructor() {
			stats.nodes++;
			this.outputs = new Set();
		}

		connect(destination) {
			this.outputs.add(destination);
			return destination;
		}

		disconnect(destination) {
			if (destination) {
				this.outputs.delete(destination);
			} else {
				this.outputs.clear();
			}
		}
	}
	class Gain extends Node {
		constructor() {
			super();
			this.gain = new Param('gainWrites');
			stats.gains.push(this);
		}
	}
	class Source extends Node {
		constructor() {
			super();
			this.playbackRate = new Param('rateWrites');
			stats.sources.push(this);
		}

		start() {}

		stop() {}
	}
	class WorkletNode extends Node {
		constructor(_context, name, options = {}) {
			super();
			this.name = name;
			this.options = options;
			this.port = { onmessage: null };
			this.parameters = new Map([['id', new Param('paramEvents')], ['scale', new Param('paramEvents')]]);
			stats.worklets.push(this);
		}
	}
	const audioContext = {
		sampleRate: SAMPLE_RATE,
		currentTime: 0,
		destination: new Node(),
		createGain: () => new Gain(),
		createChannelSplitter: () => new Node(),
		createChannelMerger: () => new Node(),
		createBufferSource: () => new Source(),
		audioWorklet: { addModule: () => Promise.resolve() },
	};
	return { audioContext, stats, WorkletNode };
}

function loadDriver({ shareMemory = false } = {}) {
	const mock = createAudioMock();
	const errors = [];
	const context = {
		LibraryManager: { library: {} },
		autoAddDeps() {},
		mergeInto: (target, values) => Object.assign(target, values),
		GodotRuntime: { error: (...args) => errors.push(args.join(' ')) },
		AudioWorkletNode: mock.WorkletNode,
	};
	if (shareMemory) {
		context.crossOriginIsolated = true;
	}
	vm.runInNewContext(source, context);
	const driver = context.GodotSampleDriver(mock.audioContext, 'godot.audio.position.worklet.js');
	driver.setBusCount(1);
	driver.createStream('stream', { length: SAMPLE_RATE });
	return { driver, errors, stats: mock.stats };
}

// Lets the driver attach the position worklet, which it does from a promise.
const settle = () => new Promise((resolve) => {
	setImmediate(resolve);
});
const fullVolume = () => new Float32Array(8).fill(0.5);
// The bus owns the first three gain nodes, the first mixer the next six, in Web Audio channel order.
const MIXER_GAIN_RIGHT = 3 + 1;

test('sample driver: a second sound reuses the volume mixer and position worklet of the first', async () => {
	const { driver, stats, errors } = loadDriver();
	let playback = driver.createPlayback('first', 'stream');
	playback.setVolumes([0], fullVolume());
	playback.start(0);
	await settle();
	// Bus (3), one mixer (8), one source, one worklet. The mixer attached
	// before the sound started is the one it plays through.
	assert.equal(stats.nodes, 1 + 3 + 8 + 1 + 1);
	const mixerInput = [...stats.sources[0].outputs].find((node) => node !== stats.worklets[0]);
	assert.ok(mixerInput);

	driver.removePlayback('first');
	assert.equal(stats.sources[0].outputs.size, 0);

	playback = driver.createPlayback('second', 'stream');
	playback.setVolumes([0], fullVolume());
	playback.start(0);
	await settle();
	// Only the buffer source is new.
	assert.equal(stats.nodes, 1 + 3 + 8 + 2 + 1);
	assert.equal(stats.worklets.length, 1);
	assert.ok(stats.sources[1].outputs.has(mixerInput));
	assert.ok(stats.sources[1].outputs.has(stats.worklets[0]));
	assert.deepEqual(errors, []);
});

test('sample driver: unchanged volumes and pitch are not written again', async () => {
	const { driver, stats } = loadDriver();
	const playback = driver.createPlayback('playback', 'stream');
	playback.setVolumes([0], fullVolume());
	playback.setPitchScale(1.25);
	playback.start(0);
	await settle();
	assert.equal(stats.sources[0].playbackRate.value, 1.25);
	assert.equal(stats.worklets[0].parameters.get('scale').value, 1.25);
	assert.equal(stats.gains[MIXER_GAIN_RIGHT].gain.value, 0.5);

	const { gainWrites, rateWrites, paramEvents } = stats;
	playback.setVolumes([0], fullVolume());
	playback.setPitchScale(1.25);
	assert.deepEqual([stats.gainWrites, stats.rateWrites, stats.paramEvents], [gainWrites, rateWrites, paramEvents]);

	const quieterRight = fullVolume();
	quieterRight[1] = 0.25;
	playback.setVolumes([0], quieterRight);
	assert.equal(stats.gainWrites, gainWrites + 1);
	assert.equal(stats.gains[MIXER_GAIN_RIGHT].gain.value, 0.25);

	playback.setPitchScale(1.5);
	assert.deepEqual([stats.rateWrites, stats.paramEvents], [rateWrites + 1, paramEvents + 1]);
	assert.equal(stats.sources[0].playbackRate.value, 1.5);
});

test('sample driver: resuming a paused sound restores its rate', async () => {
	const { driver, stats } = loadDriver();
	const playback = driver.createPlayback('playback', 'stream');
	playback.setVolumes([0], fullVolume());
	playback.setPitchScale(1.25);
	playback.start(0);
	await settle();
	playback.pause(true);
	assert.equal(stats.sources[0].playbackRate.value, 0);
	assert.equal(stats.worklets[0].parameters.get('scale').value, 0);
	// Kept for the resume, not applied while paused.
	playback.setPitchScale(2);
	assert.equal(stats.sources[0].playbackRate.value, 0);
	playback.pause(false);
	assert.equal(stats.sources[0].playbackRate.value, 2);
	assert.equal(stats.worklets[0].parameters.get('scale').value, 2);
});

test('sample driver: a volume array that is too short is rejected', () => {
	const { driver, stats, errors } = loadDriver();
	const playback = driver.createPlayback('playback', 'stream');
	playback.setVolumes([0], new Float32Array(4));
	assert.equal(stats.gainWrites, 0);
	assert.equal(errors.length, 1);
});

test('sample driver: the position follows worklet messages and wraps a loop', async () => {
	const { driver, stats } = loadDriver();
	driver.createStream('loop', { length: SAMPLE_RATE }, { loopMode: 'forward', loopBegin: 1000, loopEnd: 5000 });
	const playback = driver.createPlayback('playback', 'loop');
	playback.setVolumes([0], fullVolume());
	playback.start(0);
	await settle();
	const worklet = stats.worklets[0];
	assert.equal(worklet.options.processorOptions, undefined);
	const id = worklet.parameters.get('id').value;

	worklet.port.onmessage({ data: [id, 1024] });
	assert.equal(playback.getPlaybackPosition(), 1024 / SAMPLE_RATE);
	// A message meant for the worklet's previous user.
	worklet.port.onmessage({ data: [id + 1, 1024] });
	assert.equal(playback.getPlaybackPosition(), 1024 / SAMPLE_RATE);
	// Three passes of the 4000 frame loop in a single report.
	worklet.port.onmessage({ data: [id, 12010] });
	assert.equal(playback.getPlaybackPosition(), 1034 / SAMPLE_RATE);
});

test('sample driver: a page that shares memory reads the position from the counter', async () => {
	const { driver, stats } = loadDriver({ shareMemory: true });
	const playback = driver.createPlayback('playback', 'stream');
	playback.setVolumes([0], fullVolume());
	playback.start(0);
	await settle();
	const worklet = stats.worklets[0];
	const buffer = worklet.options.processorOptions.positionBuffer;
	assert.equal(Object.prototype.toString.call(buffer), '[object SharedArrayBuffer]');
	assert.equal(worklet.port.onmessage, null);
	const counter = new Int32Array(buffer);
	const id = worklet.parameters.get('id').value;

	// The processor has not picked this playback up yet: the count is somebody else's.
	Atomics.store(counter, 0, id + 1);
	Atomics.store(counter, 1, 9999);
	assert.equal(playback.getPlaybackPosition(), 0);

	Atomics.store(counter, 1, 0);
	Atomics.store(counter, 0, id);
	Atomics.store(counter, 1, 2048);
	assert.equal(playback.getPlaybackPosition(), 2048 / SAMPLE_RATE);
	assert.equal(playback.getPlaybackPosition(), 2048 / SAMPLE_RATE);
	Atomics.store(counter, 1, 2528);
	assert.equal(playback.getPlaybackPosition(), 2528 / SAMPLE_RATE);

	// The next sound gets the same worklet and counter, and starts from zero.
	driver.removePlayback('playback');
	const next = driver.createPlayback('next', 'stream');
	next.setVolumes([0], fullVolume());
	next.start(0);
	await settle();
	assert.equal(stats.worklets.length, 1);
	assert.equal(next.getPlaybackPosition(), 0);
	Atomics.store(counter, 1, 0);
	Atomics.store(counter, 0, worklet.parameters.get('id').value);
	Atomics.store(counter, 1, 256);
	assert.equal(next.getPlaybackPosition(), 256 / SAMPLE_RATE);
});

function loadProcessor() {
	let Processor = null;
	class AudioWorkletProcessor {
		constructor() {
			const posted = [];
			this.port = { posted, postMessage: (message) => posted.push([...message]) };
		}
	}
	vm.runInNewContext(workletSource, {
		AudioWorkletProcessor,
		registerProcessor: (_name, processor) => {
			Processor = processor;
		},
	});
	return Processor;
}

const quantum = () => [[new Float32Array(128)]];
const silence = () => [[]];
const parameters = (id, scale = 1) => ({ id: [id], scale: [scale] });

test('position worklet: posts every eighth quantum, scaled by pitch', () => {
	const processor = new (loadProcessor())();
	for (let i = 0; i < 7; i++) {
		processor.process(quantum(), [], parameters(5));
	}
	assert.deepEqual(processor.port.posted, []);
	processor.process(quantum(), [], parameters(5));
	assert.deepEqual(processor.port.posted, [[5, 1024]]);
	for (let i = 0; i < 8; i++) {
		processor.process(quantum(), [], parameters(5, 0.5));
	}
	assert.deepEqual(processor.port.posted, [[5, 1024], [5, 512]]);
});

test('position worklet: reports the remainder when the source goes quiet', () => {
	const processor = new (loadProcessor())();
	for (let i = 0; i < 3; i++) {
		processor.process(quantum(), [], parameters(5));
	}
	processor.process(silence(), [], parameters(5));
	processor.process(silence(), [], parameters(5));
	assert.deepEqual(processor.port.posted, [[5, 384]]);
});

test('position worklet: frames counted for the previous playback are not reported to the next', () => {
	const processor = new (loadProcessor())();
	for (let i = 0; i < 3; i++) {
		processor.process(quantum(), [], parameters(5));
	}
	for (let i = 0; i < 8; i++) {
		processor.process(quantum(), [], parameters(6));
	}
	assert.deepEqual(processor.port.posted, [[6, 1024]]);
});

test('position worklet: with a shared buffer it counts there and posts nothing', () => {
	const buffer = new SharedArrayBuffer(2 * Int32Array.BYTES_PER_ELEMENT);
	const counter = new Int32Array(buffer);
	const processor = new (loadProcessor())({ processorOptions: { positionBuffer: buffer } });
	for (let i = 0; i < 20; i++) {
		processor.process(quantum(), [], parameters(5));
	}
	assert.deepEqual([...counter], [5, 20 * 128]);
	processor.process(silence(), [], parameters(5));
	assert.deepEqual(processor.port.posted, []);

	// Handed to another playback: its count starts from zero.
	processor.process(quantum(), [], parameters(6, 0.5));
	assert.deepEqual([...counter], [6, 64]);

	// The counter wraps as a 32-bit integer and the reader takes wrapping differences.
	processor.frames = 2 ** 31 - 64;
	processor.process(silence(), [], parameters(6));
	processor.process(quantum(), [], parameters(6));
	const before = (2 ** 31 - 64) | 0;
	assert.equal((Atomics.load(counter, 1) - before) | 0, 128);
	assert.ok(Atomics.load(counter, 1) < 0);
});
