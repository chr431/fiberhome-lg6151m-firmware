'use strict';
'require baseclass';

/*
 * Zero-dependency browser LAN speedtest runner for lg6151m-speedtestd.
 *
 * Uses only standard Web APIs safe on plain HTTP (ADR-0064 decision 8):
 * - Download: concurrent fetch() streaming with AbortController.
 * - Upload:   concurrent XMLHttpRequest Keep-Alive POST loops with a single
 *             reusable pseudo-random Uint8Array (xorshift32), calibrated by
 *             server-side /stats ul_bytes and uptime_ms.
 * - No history is stored anywhere (volatile in-memory state only).
 */

function formatBaseUrl(proto, hostname, port) {
	var p = (proto === 'https') ? 'https' : 'http';
	var h = String(hostname || '').trim();
	if (h.indexOf(':') >= 0 && h.charAt(0) !== '[')
		h = '[' + h + ']';
	return p + '://' + h + ':' + String(port);
}

function fillRandomBuffer(u8) {
	var x = 0x6c673631;
	var n = u8.length;
	for (var i = 0; i < n; i++) {
		x ^= (x << 13) >>> 0;
		x ^= (x >>> 17) >>> 0;
		x ^= (x << 5) >>> 0;
		var b = x & 0xff;
		u8[i] = (b === 0) ? 0xa5 : b;
	}
	return u8;
}

function computeJitterMs(samples) {
	if (!Array.isArray(samples) || samples.length < 2)
		return 0;
	var sum = 0;
	for (var i = 1; i < samples.length; i++)
		sum += Math.abs(samples[i] - samples[i - 1]);
	return sum / (samples.length - 1);
}

function buildSvgPoints(samples, width, height, maxVal) {
	if (!Array.isArray(samples) || samples.length === 0)
		return '';
	var w = Math.max(1, width);
	var h = Math.max(1, height);
	var cap = (maxVal > 0) ? maxVal : 1;
	var denom = Math.max(1, samples.length - 1);
	var pts = [];
	for (var i = 0; i < samples.length; i++) {
		var x = (samples.length === 1) ? 0 : ((i / denom) * w);
		var v = Math.max(0, samples[i]);
		var y = h - (Math.min(v, cap) / cap) * h;
		pts.push(x.toFixed(1) + ',' + y.toFixed(1));
	}
	return pts.join(' ');
}

function nowMs() {
	return (window.performance && typeof window.performance.now === 'function')
		? window.performance.now()
		: Date.now();
}

function sleepMs(ms, signal) {
	return new Promise(function(resolve) {
		if (signal && signal.aborted) {
			resolve();
			return;
		}
		var done = false;
		var timer = window.setTimeout(finish, ms);
		function finish() {
			if (done) return;
			done = true;
			window.clearTimeout(timer);
			if (signal)
				signal.removeEventListener('abort', finish);
			resolve();
		}
		if (signal)
			signal.addEventListener('abort', finish, { once: true });
	});
}

function pingOnce(baseUrl, token, timeoutMs, outerSignal) {
	var ctrl = new AbortController();
	var timedOut = false;
	var timer = window.setTimeout(function() {
		timedOut = true;
		ctrl.abort();
	}, timeoutMs);
	function onOuterAbort() {
		ctrl.abort();
	}
	if (outerSignal) {
		if (outerSignal.aborted) {
			window.clearTimeout(timer);
			return Promise.reject({ code: 'ABORTED', message: 'aborted' });
		}
		outerSignal.addEventListener('abort', onOuterAbort, { once: true });
	}
	var t0 = nowMs();
	return fetch(baseUrl + '/ping', {
		method: 'GET',
		mode: 'cors',
		cache: 'no-store',
		credentials: 'omit',
		headers: { 'X-Speedtest-Token': token },
		signal: ctrl.signal
	}).then(function(res) {
		var dt = Math.max(0, nowMs() - t0);
		if (res.status !== 204 && res.status !== 200)
			throw { code: 'HTTP_ERROR', status: res.status, message: 'HTTP ' + res.status };
		return dt;
	}).catch(function(err) {
		if (outerSignal && outerSignal.aborted)
			throw { code: 'ABORTED', message: 'aborted' };
		if (timedOut)
			throw { code: 'TIMEOUT', message: 'timeout' };
		if (err && err.code)
			throw err;
		throw { code: 'UNREACHABLE', message: (err && err.message) ? err.message : 'network error' };
	}).finally(function() {
		window.clearTimeout(timer);
		if (outerSignal)
			outerSignal.removeEventListener('abort', onOuterAbort);
	});
}

function fetchStats(baseUrl, token, reset, outerSignal, timeoutMs) {
	var path = reset ? '/stats?reset=1' : '/stats';
	var ctrl = new AbortController();
	var ms = (typeof timeoutMs === 'number' && timeoutMs > 0) ? timeoutMs : 1500;
	var timer = window.setTimeout(function() {
		ctrl.abort();
	}, ms);
	function onOuterAbort() {
		ctrl.abort();
	}
	if (outerSignal) {
		if (outerSignal.aborted) {
			window.clearTimeout(timer);
			return Promise.reject(createAbortError());
		}
		outerSignal.addEventListener('abort', onOuterAbort, { once: true });
	}
	return fetch(baseUrl + path, {
		method: 'GET',
		mode: 'cors',
		cache: 'no-store',
		credentials: 'omit',
		headers: { 'X-Speedtest-Token': token },
		signal: ctrl.signal
	}).then(function(res) {
		if (!res.ok)
			throw new Error('stats HTTP ' + res.status);
		return res.json();
	}).finally(function() {
		window.clearTimeout(timer);
		if (outerSignal)
			outerSignal.removeEventListener('abort', onOuterAbort);
	});
}

function createAbortError() {
	return { code: 'ABORTED', message: 'aborted' };
}

function runDownloadPhase(opts, state, notify) {
	var baseUrl = opts.baseUrl;
	var authTok = opts.auth;
	var streams = opts.streams;
	var durationMs = opts.dlDurationMs;
	var warmupMs = opts.warmupMs;
	var outerSignal = opts.signal;

	var dlCtrl = new AbortController();
	function onOuterAbort() { dlCtrl.abort(); }
	if (outerSignal)
		outerSignal.addEventListener('abort', onOuterAbort, { once: true });

	var totalBytes = 0;
	var activeWorkers = [];
	var dlChunkBytes = (streams >= 6) ? (16 * 1024 * 1024) : 536870912;

	function dlWorker() {
		function loop() {
			if (dlCtrl.signal.aborted)
				return Promise.resolve();
			return fetch(baseUrl + '/dl?bytes=' + dlChunkBytes, {
				method: 'GET',
				mode: 'cors',
				cache: 'no-store',
				credentials: 'omit',
				headers: { 'X-Speedtest-Token': authTok },
				signal: dlCtrl.signal
			}).then(function(res) {
				if (!res.ok || !res.body)
					throw new Error('dl HTTP ' + res.status);
				var reader = res.body.getReader();
				function pump() {
					return reader.read().then(function(chunk) {
						if (dlCtrl.signal.aborted) {
							try { reader.cancel(); } catch (e) {}
							return;
						}
						if (chunk.done)
							return loop();
						if (chunk.value)
							totalBytes += chunk.value.byteLength;
						return pump();
					});
				}
				return pump();
			}).catch(function() {
				if (dlCtrl.signal.aborted)
					return;
				return sleepMs(50, dlCtrl.signal).then(loop);
			});
		}
		return loop();
	}

	for (var i = 0; i < streams; i++)
		activeWorkers.push(dlWorker());

	var startMs = nowMs();
	var warmed = false;
	var steadyBytes0 = 0;
	var steadyTime0 = 0;
	var lastBytes = 0;
	var lastTime = startMs;
	var loadedPings = [];
	var pingInFlight = false;
	var statsInFlight = false;

	function sampleLoop() {
		if (outerSignal && outerSignal.aborted) {
			dlCtrl.abort();
			return Promise.reject(createAbortError());
		}
		var now = nowMs();
		var elapsed = now - startMs;
		state.progress = Math.min(1, elapsed / durationMs);

		if (!warmed && elapsed >= warmupMs) {
			warmed = true;
			steadyBytes0 = totalBytes;
			steadyTime0 = now;
			lastBytes = totalBytes;
			lastTime = now;
			fetchStats(baseUrl, authTok, true, dlCtrl.signal, 1500).catch(function() {});
		} else {
			var dt = Math.max(1, now - lastTime);
			var db = Math.max(0, totalBytes - lastBytes);
			var instMbps = (db * 8) / (dt * 1000);
			lastBytes = totalBytes;
			lastTime = now;
			if (warmed) {
				state.dlCurrentMbps = instMbps;
				state.dlSeries.push(instMbps);
				if (elapsed > steadyTime0 - startMs + 50) {
					state.dlMbps = ((totalBytes - steadyBytes0) * 8) / (Math.max(1, now - steadyTime0) * 1000);
				}
			} else {
				state.dlCurrentMbps = instMbps;
			}
			if (!statsInFlight) {
				statsInFlight = true;
				fetchStats(baseUrl, authTok, false, dlCtrl.signal, 1500).then(function(st) {
					if (st && typeof st.cpu_pct === 'number') {
						state.cpuPct = st.cpu_pct;
						if (typeof st.cpu_max_core_pct === 'number')
							state.cpuMaxPct = Math.max(state.cpuMaxPct, st.cpu_max_core_pct);
					}
				}).catch(function() {}).finally(function() {
					statsInFlight = false;
				});
			}
			if (!pingInFlight && streams <= 5) {
				pingInFlight = true;
				pingOnce(baseUrl, authTok, 1500, dlCtrl.signal).then(function(ms) {
					loadedPings.push(ms);
					var sum = 0;
					for (var k = 0; k < loadedPings.length; k++) sum += loadedPings[k];
					state.loadedDlRttMs = sum / loadedPings.length;
				}).catch(function() {}).finally(function() {
					pingInFlight = false;
				});
			}
		}

		notify();

		if (elapsed >= durationMs) {
			var finalNow = nowMs();
			if (warmed && finalNow > steadyTime0) {
				state.dlMbps = ((totalBytes - steadyBytes0) * 8) / ((finalNow - steadyTime0) * 1000);
			} else if (finalNow > startMs) {
				state.dlMbps = (totalBytes * 8) / ((finalNow - startMs) * 1000);
			}
			state.progress = 1;
			notify();
			dlCtrl.abort();
			return Promise.all(activeWorkers).then(function() {
				if (outerSignal && outerSignal.aborted)
					return;
				return fetchStats(baseUrl, authTok, false, outerSignal, 1500).then(function(st) {
					if (st && typeof st.cpu_pct === 'number') {
						state.cpuPct = st.cpu_pct;
						if (typeof st.cpu_max_core_pct === 'number')
							state.cpuMaxPct = Math.max(state.cpuMaxPct, st.cpu_max_core_pct);
						notify();
					}
				}).catch(function() {});
			}).then(function() {
				if (outerSignal)
					outerSignal.removeEventListener('abort', onOuterAbort);
			});
		}

		return sleepMs(250, outerSignal).then(sampleLoop);
	}

	return sleepMs(250, outerSignal).then(sampleLoop).catch(function(err) {
		dlCtrl.abort();
		if (outerSignal)
			outerSignal.removeEventListener('abort', onOuterAbort);
		throw err;
	});
}

function runUploadPhase(opts, state, notify) {
	var baseUrl = opts.baseUrl;
	var authTok = opts.auth;
	var streams = opts.streams;
	var durationMs = opts.ulDurationMs;
	var warmupMs = opts.warmupMs;
	var outerSignal = opts.signal;

	var payload = fillRandomBuffer(new Uint8Array(4 * 1024 * 1024));
	var stopped = false;
	var xhrs = [];

	function abortAll() {
		stopped = true;
		for (var i = 0; i < xhrs.length; i++) {
			if (xhrs[i]) {
				try { xhrs[i].abort(); } catch (e) {}
			}
		}
	}

	function onOuterAbort() { abortAll(); }
	if (outerSignal)
		outerSignal.addEventListener('abort', onOuterAbort, { once: true });

	function startWorker(idx) {
		if (stopped || (outerSignal && outerSignal.aborted))
			return;
		var xhr = new XMLHttpRequest();
		xhrs[idx] = xhr;
		var completed = false;
		xhr.open('POST', baseUrl + '/ul', true);
		xhr.setRequestHeader('X-Speedtest-Token', authTok);
		xhr.setRequestHeader('Content-Type', 'application/octet-stream');
		xhr.onreadystatechange = function() {
			if (xhr.readyState !== 4 || completed)
				return;
			completed = true;
			if (!stopped && !(outerSignal && outerSignal.aborted)) {
				if (xhr.status === 200)
					startWorker(idx);
				else
					window.setTimeout(function() { startWorker(idx); }, 80);
			}
		};
		xhr.onerror = function() {
			if (!completed) {
				completed = true;
				if (!stopped && !(outerSignal && outerSignal.aborted))
					window.setTimeout(function() { startWorker(idx); }, 80);
			}
		};
		xhr.send(payload);
	}

	for (var i = 0; i < streams; i++)
		startWorker(i);

	var startMs = nowMs();
	var warmed = false;
	var baseUptimeMs = 0;
	var lastUptimeMs = 0;
	var lastUlBytes = 0;
	var loadedPings = [];
	var pingInFlight = false;

	function sampleLoop() {
		if (outerSignal && outerSignal.aborted) {
			abortAll();
			if (outerSignal)
				outerSignal.removeEventListener('abort', onOuterAbort);
			return Promise.reject(createAbortError());
		}

		var elapsed = nowMs() - startMs;
		state.progress = Math.min(1, elapsed / durationMs);

		var statsPromise;
		if (!warmed && elapsed >= warmupMs) {
			statsPromise = fetchStats(baseUrl, authTok, true, outerSignal, 1500).then(function(st) {
				if (!st || typeof st.uptime_ms !== 'number')
					return;
				warmed = true;
				baseUptimeMs = st.uptime_ms;
				lastUptimeMs = st.uptime_ms;
				lastUlBytes = 0;
			}).catch(function() {});
		} else {
			statsPromise = fetchStats(baseUrl, authTok, false, outerSignal, 1500).then(function(st) {
				if (!st)
					return;
				if (typeof st.cpu_pct === 'number') {
					state.cpuPct = st.cpu_pct;
					if (typeof st.cpu_max_core_pct === 'number')
						state.cpuMaxPct = Math.max(state.cpuMaxPct, st.cpu_max_core_pct);
				}
				if (warmed && typeof st.uptime_ms === 'number' && typeof st.ul_bytes === 'number') {
					var dtTotal = Math.max(1, st.uptime_ms - baseUptimeMs);
					state.ulMbps = (st.ul_bytes * 8) / (dtTotal * 1000);
					var dtInt = st.uptime_ms - lastUptimeMs;
					if (dtInt >= 100) {
						var db = Math.max(0, st.ul_bytes - lastUlBytes);
						var instMbps = (db * 8) / (dtInt * 1000);
						state.ulCurrentMbps = instMbps;
						state.ulSeries.push(instMbps);
						lastUptimeMs = st.uptime_ms;
						lastUlBytes = st.ul_bytes;
					}
				}
			}).catch(function() {});
		}

		if (warmed && !pingInFlight && streams <= 5) {
			pingInFlight = true;
			pingOnce(baseUrl, authTok, 1500, outerSignal).then(function(ms) {
				loadedPings.push(ms);
				var sum = 0;
				for (var k = 0; k < loadedPings.length; k++) sum += loadedPings[k];
				state.loadedUlRttMs = sum / loadedPings.length;
			}).catch(function() {}).finally(function() {
				pingInFlight = false;
			});
		}

		return statsPromise.then(function() {
			notify();
			if (elapsed >= durationMs) {
				state.progress = 1;
				notify();
				abortAll();
				if (outerSignal)
					outerSignal.removeEventListener('abort', onOuterAbort);
				return;
			}
			return sleepMs(250, outerSignal).then(sampleLoop);
		});
	}

	return sleepMs(250, outerSignal).then(sampleLoop).catch(function(err) {
		abortAll();
		if (outerSignal)
			outerSignal.removeEventListener('abort', onOuterAbort);
		throw err;
	});
}

function run(opts) {
	var streams = parseInt(opts.streams, 10);
	if (streams !== 1 && streams !== 4 && streams !== 6)
		streams = 4;
	var dlDurationMs = opts.dlDurationMs || 8000;
	var ulDurationMs = opts.ulDurationMs || 8000;
	var warmupMs = (opts.warmupMs !== undefined) ? opts.warmupMs : 1500;
	var signal = opts.signal || null;

	var state = {
		phase: 'probe',
		progress: 0,
		idleRttMs: null,
		idleRttMinMs: null,
		idleRttMaxMs: null,
		jitterMs: null,
		loadedDlRttMs: null,
		loadedUlRttMs: null,
		dlMbps: 0,
		dlCurrentMbps: 0,
		ulMbps: 0,
		ulCurrentMbps: 0,
		dlSeries: [],
		ulSeries: [],
		cpuPct: 0,
		cpuMaxPct: 0
	};

	function notify() {
		if (typeof opts.onUpdate === 'function')
			opts.onUpdate(state);
	}
	function setPhase(name) {
		state.phase = name;
		state.progress = 0;
		if (typeof opts.onPhase === 'function')
			opts.onPhase(name, state);
		notify();
	}

	var runOpts = {
		baseUrl: opts.baseUrl,
		auth: opts.auth,
		streams: streams,
		dlDurationMs: dlDurationMs,
		ulDurationMs: ulDurationMs,
		warmupMs: warmupMs,
		signal: signal
	};

	setPhase('probe');
	return pingOnce(opts.baseUrl, opts.auth, 1500, signal).then(function() {
		if (typeof opts.onClientIp === 'function') {
			fetchStats(opts.baseUrl, opts.auth, false, signal, 1500).then(function(st) {
				if (st && st.client_ip)
					opts.onClientIp(st.client_ip);
			}).catch(function() {});
		}
		setPhase('ping');
		var samples = [];
		function doPing(i) {
			if (signal && signal.aborted)
				return Promise.reject(createAbortError());
			if (i >= 10)
				return Promise.resolve();
			return pingOnce(opts.baseUrl, opts.auth, 1500, signal).then(function(ms) {
				samples.push(ms);
				state.progress = samples.length / 10;
				var sum = 0, mn = ms, mx = ms;
				for (var k = 0; k < samples.length; k++) {
					sum += samples[k];
					if (samples[k] < mn) mn = samples[k];
					if (samples[k] > mx) mx = samples[k];
				}
				state.idleRttMs = sum / samples.length;
				state.idleRttMinMs = mn;
				state.idleRttMaxMs = mx;
				state.jitterMs = computeJitterMs(samples);
				notify();
				return sleepMs(40, signal).then(function() { return doPing(i + 1); });
			});
		}
		return doPing(0);
	}).then(function() {
		setPhase('download');
		return runDownloadPhase(runOpts, state, notify);
	}).then(function() {
		setPhase('upload');
		return runUploadPhase(runOpts, state, notify);
	}).then(function() {
		setPhase('done');
		return state;
	});
}

return baseclass.extend({
	ASSET_REV: '__LG_ASSET_REV__',
	formatBaseUrl: formatBaseUrl,
	fillRandomBuffer: fillRandomBuffer,
	computeJitterMs: computeJitterMs,
	buildSvgPoints: buildSvgPoints,
	run: run
});
