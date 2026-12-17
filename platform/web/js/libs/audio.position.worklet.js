/**************************************************************************/
/*  godot.audio.position.worklet.js                                                      */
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

/**
 * Number of render quanta between position messages, for pages that cannot
 * share memory with the processor. A quantum is 128 frames, so every playing
 * sound renders 375 of them per second at 48 kHz, while the main thread reads
 * a position once per frame at most.
 */
const MESSAGE_INTERVAL_QUANTA = 8;

class GodotPositionReportingProcessor extends AudioWorkletProcessor {
	static get parameterDescriptors() {
		return [
			{
				name: 'id',
				defaultValue: 0,
				minValue: 0,
				maxValue: 16777215,
				automationRate: 'k-rate',
			},
			{
				name: 'scale',
				defaultValue: 1,
				minValue: 0,
				maxValue: 4,
				automationRate: 'k-rate',
			},
		];
	}

	constructor(...args) {
		super(...args);
		// When the page can share memory, the count goes into a buffer the
		// main thread reads on demand, and nothing is posted: [id, frames].
		const options = args[0] ?? {};
		const processorOptions = options['processorOptions'] ?? {};
		const positionBuffer = processorOptions['positionBuffer'] ?? null;
		/** @type {Int32Array?} */
		this.shared = positionBuffer != null ? new Int32Array(positionBuffer) : null;
		// Playback being counted. No playback has a negative id.
		this.id = -1;
		// Shared: frames counted for `id`. Otherwise: frames not posted yet.
		this.frames = 0;
		this.quanta = 0;
	}

	_post() {
		if (this.frames > 0) {
			this.port.postMessage([this.id, this.frames]);
		}
		this.frames = 0;
		this.quanta = 0;
	}

	process(inputs, _outputs, parameters) {
		const id = parameters['id'][0];
		if (id !== this.id) {
			// The node was handed to another playback: start its count from
			// zero, and only then let the main thread see the new id.
			this.id = id;
			this.frames = 0;
			this.quanta = 0;
			if (this.shared != null) {
				Atomics.store(this.shared, 1, 0);
				Atomics.store(this.shared, 0, id);
			}
		}

		const input = inputs.length > 0 ? inputs[0] : null;
		if (input != null && input.length > 0) {
			this.frames += input[0].length * parameters['scale'][0];
			if (this.shared != null) {
				// Stored modulo 2^32; the reader takes wrapping differences.
				Atomics.store(this.shared, 1, Math.floor(this.frames));
			} else if (++this.quanta >= MESSAGE_INTERVAL_QUANTA) {
				this._post();
			}
		} else if (this.shared == null && this.frames > 0) {
			// The source went quiet: report the remainder now.
			this._post();
		}
		return true;
	}
}

registerProcessor('godot-position-reporting-processor', GodotPositionReportingProcessor);
