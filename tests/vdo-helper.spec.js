const { test, expect } = require("@playwright/test");

const baseParams = {
	room: "cellular-test",
	label: "tester",
	vdoBase: "http://127.0.0.1:8188/vdo-stub",
	chunked: "2500",
	chunkbitrate: "2500",
	bitrate: "2500",
	chunkadaptceil: "2500",
};

test("clears missing video from both indicators and requests only the previously known stream", async ({ page }) => {
    await page.clock.install();
    let active = true;
    await page.route("**/intervals", route => route.fulfill({ contentType: "application/json", body: JSON.stringify([
        ...(active ? [
        { type: "videoTimecode", userId: "remote-user", interval: 3, timecode: 0,
          intervalMeasurementSeen: true, bufferCalculated: true, receiverBufferMs: 800,
          receiverBufferFinal: true, syncRoute: "VDO" }
        ] : [])
    ]) }));
    await page.goto(helperUrl({ label: "local-user" }));
    const frame = await vdoFrame(page);
    const app = frame.parentFrame();
    await expect(page.locator("#peer-sync-light-remote-user")).toBeVisible();
    await frame.evaluate(() => parent.postMessage({ streamIDs: { known_stream: "remote-user" } }, "*"));
    await expect(app.locator(".peer-light.ok")).toHaveCount(1);
    await expect(page.locator("#peer-sync-light-remote-user")).toHaveClass(/ok/);
    await frame.evaluate(() => parent.postMessage({ streamIDs: {} }, "*"));
    await expect(app.locator(".peer-light.ok")).toHaveCount(0);
    await expect(page.locator("#peer-sync-light-remote-user")).not.toHaveClass(/ok/);
    await expect(page.locator("#peer-sync-light-remote-user")).toHaveAttribute("aria-label", /video missing/i);
    for (let i = 0; i < 8; i++) {
        await page.clock.runFor(2500);
    }
    await expect.poll(() => frame.evaluate(() => received.filter(m => m.requestStream === "known_stream").length)).toBe(1);
    const cleanupResult = await frame.evaluate(() => {
        const cleanup = received.find(m => m.function === "eval" && m.value.includes("waitingWatchList"));
        window.session = { rpcs: {}, waitingWatchList: { known_stream: true, unrelated_stream: true } };
        (0, eval)(cleanup.value);
        const missingCleared = !session.waitingWatchList.known_stream && session.waitingWatchList.unrelated_stream;
        session.rpcs.peer = { streamID: "known_stream" };
        session.waitingWatchList.known_stream = true;
        (0, eval)(cleanup.value);
        return { missingCleared, livePreserved: session.waitingWatchList.known_stream };
    });
    expect(cleanupResult).toEqual({ missingCleared: true, livePreserved: true });
    await page.clock.fastForward(2500);
    expect(await frame.evaluate(() => received.filter(m => m.requestStream).length)).toBe(1);
    expect(await frame.evaluate(() => received.some(m => m.hangup || m.reload))).toBe(false);
    await frame.evaluate(() => parent.postMessage({ streamIDs: { known_stream: "remote-user" } }, "*"));
    await expect(app.locator(".peer-light.ok")).toHaveCount(1);
    await expect(page.locator("#peer-sync-light-remote-user")).toHaveClass(/ok/);
    await frame.evaluate(() => parent.postMessage({ streamIDs: {} }, "*"));
    active = false;
    for (let i = 0; i < 16; i++) await page.clock.runFor(2500);
    expect(await frame.evaluate(() => received.filter(m => m.requestStream).length)).toBe(1);
});

function helperUrl(overrides = {}) {
	const params = new URLSearchParams({ ...baseParams, ...overrides });
	return "/buffer-room?" + params.toString();
}

for (const failure of ["app closed", "server connection lost"]) {
    test(`warns that sync is off and clears when it returns: ${failure}`, async ({ page }) => {
        await page.clock.install();
        let running = true;
        let wallClockMs = 1000;
        await page.route("**/intervals", route => {
            if (!running && failure === "app closed") return route.abort();
            if (running) wallClockMs += 500;
            return route.fulfill({ contentType: "application/json", body: JSON.stringify([
                { type: "intervalInfo", interval: 3, bpm: 120, bpi: 16, wallClockMs, localUserKey: "local-user" },
                { type: "videoTimecode", userId: "remote-user", interval: 3, timecode: 0,
                  intervalMeasurementSeen: true, bufferCalculated: true, receiverBufferMs: 800,
                  receiverBufferFinal: true, syncRoute: "CHAT" }
            ]) });
        });
        const poll = async times => { for (let i = 0; i < times; i++) { await page.clock.runFor(800); await page.waitForTimeout(60); } };
        await page.goto(helperUrl({ label: "local-user", vdoSyncUserKey: "local-user" }));
        const app = (await vdoFrame(page)).parentFrame();
        const warning = page.locator("#syncWarning");
        await (await vdoFrame(page)).evaluate(() => parent.postMessage({ streamIDs: { stream: "remote-user" } }, "*"));
        await poll(8);
        await expect(warning).toBeHidden();
        await expect(app.locator(".peer-route")).toHaveText("CHAT");
        await expect(page.locator("#peer-sync-light-remote-user")).toHaveClass(/ok/);

        running = false;
        await poll(9);
        await expect(warning).toBeVisible();
        await expect(warning).toContainText("Camera sync is off");
        await expect(app.locator(".peer-light.ok")).toHaveCount(0);
        await expect(page.locator("#peer-sync-light-remote-user.ok")).toHaveCount(0);

        running = true;
        await poll(4);
        await expect(warning).toBeHidden();
        await expect(app.locator(".peer-route")).toHaveText("CHAT");
    });
}

test("asks for the page to be reopened when the NINJAM name changed", async ({ page }) => {
    let clock = 1000;
    await page.route("**/intervals", route => route.fulfill({ contentType: "application/json", body: JSON.stringify([
        { type: "intervalInfo", interval: 3, bpm: 120, bpi: 16, wallClockMs: clock++, localUserKey: "tester1" }
    ]) }));
    await page.goto(helperUrl({ vdoSyncUserKey: "tester" }));
    await expect(page.locator("#syncWarning")).toContainText("name in NINJAMplus has changed");
});

for (const removal of ['roster', 'disconnect']) {
test(`does not resurrect a camera removed by ${removal} before native user discovery`, async ({ page }) => {
    let active = false;
    await page.route("**/intervals", route => route.fulfill({ contentType: "application/json",
        body: JSON.stringify(active ? [{ type: "videoTimecode", userId: "late-user", interval: 3,
            timecode: 0, intervalMeasurementSeen: true, bufferCalculated: true,
            receiverBufferMs: 800, receiverBufferFinal: true, syncRoute: "VDO" }] : []) }));
    await page.goto(helperUrl());
    const frame = await vdoFrame(page);
    await frame.evaluate((removal) => {
        parent.postMessage({ streamIDs: { departed_stream: "late-user" } }, "*");
        parent.postMessage(removal === 'roster' ? { streamIDs: {} }
            : { action: 'push-connection', streamID: 'departed_stream', value: false }, "*");
    }, removal);
    active = true;
    const light = page.locator("#peer-sync-light-late-user");
    await expect(light).toBeVisible();
    await expect(light).toHaveAttribute("aria-label", /video missing/i);
    await expect(light).not.toHaveClass(/ok/);
});
}

async function vdoFrame(page) {
	await expect.poll(() => page.frames().some((frame) => frame.url().includes("/vdo-stub/"))).toBe(true);
	return page.frames().find((frame) => frame.url().includes("/vdo-stub/"));
}

test("starts with the quality-first sync-safe profile", async ({ page }) => {
	await page.goto(helperUrl({ cameraQuality: "720p30" }));
	await expect(page.locator("#vdoCameraQuality")).toHaveValue("720p30");
	const frame = await vdoFrame(page);
	const params = new URL(frame.url()).searchParams;
	expect(params.get("quality")).toBe("1");
	expect(params.get("mfr")).toBe("30");
	expect(params.has("fps")).toBe(false);
	expect(params.get("maxvideobitrate")).toBe("2500");
	expect(params.get("chunked")).toBe("2500");
	expect(params.get("chunkadaptceil")).toBe("2500");
	expect(params.get("chunkadaptfloor")).toBe("60");
	expect(params.get("chunkadapt")).toBe("bitrate");
	expect(params.get("chunkadaptmaxdrop")).toBe("0");
	expect(params.get("chunkadaptresolution")).toBe("1");
	expect(params.get("chunkedbuffer")).toBe("500");
	expect(params.get("chunkadaptthreshold")).toBe("500");
	expect(params.get("chunkadaptinterval")).toBe("1200");
	expect(params.get("chunkbufferadaptive")).toBe("0");
	expect(params.get("chunknack")).toBe("1");
	expect(params.has("scene")).toBe(false);
	expect(params.has("view")).toBe(false);
	expect(params.has("autostart")).toBe(false);
	expect(params.has("cleanoutput")).toBe(false);
});

for (const obsParams of [{ obs: "1" }, { view: "obs" }]) {
	test("OBS scene joins without guest interaction: " + JSON.stringify(obsParams), async ({ page }) => {
		await page.route("**/intervals", route => route.fulfill({
			contentType: "application/json",
			body: JSON.stringify([{ type: "videoTimecode", userId: "remote-user", interval: 3,
				timecode: 0, receiverBufferMs: 800, receiverBufferFinal: true }])
		}));
		await page.goto("/app?" + new URLSearchParams({ ...baseParams, ...obsParams, relay: "" }));
		const frame = await vdoFrame(page);
		const params = new URL(frame.url()).searchParams;
		expect(params.get("room")).toBe(baseParams.room);
		expect(params.get("scene")).toBe("0");
		expect(params.get("cleanoutput")).toBe("1");
		await frame.evaluate(() => parent.postMessage({ streamIDs: { camera_stream: "remote-user" } }, "*"));
		const tile = page.locator("#obsGrid .obs-tile iframe");
		await expect(tile).toHaveCount(1);
		await expect(tile).toBeVisible();
		const tileParams = new URL(await tile.getAttribute("src")).searchParams;
		expect(tileParams.get("view")).toBe("camera_stream");
		expect(tileParams.get("room")).toBe(baseParams.room);
		expect(tileParams.get("solo")).toBe("1");
		expect(params.has("relay")).toBe(true);
		expect(tileParams.has("relay")).toBe(true);
		expect(tileParams.has("tcp")).toBe(false);
	});
}

async function openObsScene(page, { users, buffer = "4000" }) {
	const state = { users, revision: 1 };
	await page.route("**/intervals", route => route.fulfill({ contentType: "application/json", body: JSON.stringify([
		{ type: "intervalInfo", interval: 3, pos: 0, bpm: 120, bpi: 16, length: 1000, localUserKey: "mm-local" },
		...state.users.map(userId => ({ type: "videoTimecode", userId, interval: 3, timecode: 0,
			receiverBufferMs: 800, receiverBufferFinal: true })),
		{ type: "activeRoster", revision: String(state.revision), users: state.users }
	]) }));
	// The saved link still carries an old local name.
	await page.goto("/app?" + new URLSearchParams({ ...baseParams, obs: "1", buffer, vdoSyncUserKey: "old-name" }));
	const frame = await vdoFrame(page);
	await expect.poll(() => page.evaluate(() => vdoState.localUserKey)).toBe("mm-local");
	const announce = streams => frame.evaluate(s => parent.postMessage({ streamIDs: s }, "*"), streams);
	const states = s => frame.evaluate(v => parent.postMessage({ ninjamPeerStates: v }, "*"), s);
	return { state, frame, announce, states };
}

// Marks each camera page; a reload would lose the mark.
async function markTiles(page) {
	await expect.poll(async () => {
		const tiles = page.frames().filter(f => f.url().includes("view=cam_"));
		return (await Promise.all(tiles.map(f => f.evaluate(() => !!window.received)))).filter(Boolean).length;
	}).toBe(3);
	for (const f of page.frames().filter(f => f.url().includes("view=cam_"))) await f.evaluate(() => { window.mark = true; });
}
const markedTiles = async page => (await Promise.all(page.frames().filter(f => f.url().includes("view=cam_"))
	.map(async f => (await f.evaluate(() => window.mark === true)) ? new URL(f.url()).searchParams.get("view") : null))).filter(Boolean).sort();
const visibleTiles = page => page.locator("#obsGrid .obs-tile:not(.offline)");

test("OBS scene closes the gap at once without reloading the other cameras", async ({ page }) => {
	const { frame, announce } = await openObsScene(page, { users: ["aa-left", "zz-right"] });
	await announce({ cam_a: "aa-left", cam_m: "mm-local", cam_z: "zz-right" });
	await markTiles(page);
	await frame.evaluate(() => parent.postMessage({ action: "view-connection", value: false, streamID: "cam_m", UUID: "u" }, "*"));
	await expect(visibleTiles(page)).toHaveCount(2, { timeout: 400 });
	expect(await markedTiles(page)).toEqual(["cam_a", "cam_z"]);
	const boxes = await Promise.all([0, 1].map(i => visibleTiles(page).nth(i).boundingBox()));
	expect(Math.round(boxes[0].width + boxes[1].width)).toBe(page.viewportSize().width);
	// A camera that joins in the middle must not reload its neighbours either.
	await announce({ cam_a: "aa-left", cam_m: "mm-local", cam_z: "zz-right" });
	await expect(visibleTiles(page)).toHaveCount(3);
	expect(await markedTiles(page)).toEqual(["cam_a", "cam_z"]);
	const x = await page.evaluate(() => Object.fromEntries([...document.querySelectorAll(".obs-tile")].map(t =>
		[new URL(t.firstChild.src).searchParams.get("view"), t.getBoundingClientRect().x])));
	expect(x.cam_a).toBeLessThan(x.cam_m);
	expect(x.cam_m).toBeLessThan(x.cam_z);
});

test("OBS scene hides a dropped camera and restores it without a reload", async ({ page }) => {
	const { frame, announce, states } = await openObsScene(page, { users: ["aa-left", "zz-right"] });
	await announce({ cam_a: "aa-left", cam_m: "mm-local", cam_z: "zz-right" });
	await markTiles(page);
	await states({ cam_a: "connected", cam_m: "connected", cam_z: "disconnected" });
	await expect(visibleTiles(page)).toHaveCount(3);
	await expect.poll(async () => {
		await states({ cam_a: "connected", cam_m: "connected", cam_z: "disconnected" });
		return visibleTiles(page).count();
	}).toBe(2);
	await states({ cam_a: "connected", cam_m: "connected", cam_z: "connected" });
	await expect(visibleTiles(page)).toHaveCount(3);
	expect(await markedTiles(page)).toEqual(["cam_a", "cam_m", "cam_z"]);
	await states({ cam_a: "connected", cam_z: "connected" });
	await expect(visibleTiles(page)).toHaveCount(2);
	// Run the injected query against fake peers: one silent, one still answering.
	const sent = await frame.evaluate(() => received.find(m => m.function === "eval" && m.value.includes("ninjamPeerStates")).value);
	await frame.evaluate(code => {
		let answers = 0;
		const peer = (streamID, connectionState, count) => ({ streamID, connectionState,
			getStats: async () => new Map([["p", { type: "candidate-pair", bytesReceived: 9, responsesReceived: count() }]]) });
		window.session = { rpcs: { a: peer("cam_a", "connected", () => ++answers), m: peer("cam_m", "failed", () => 0),
			z: peer("cam_z", "connected", () => 7) } };
		(0, eval)(code);
	}, sent);
	await page.waitForTimeout(3200);
	await expect.poll(async () => {
		await frame.evaluate(code => { (0, eval)(code); }, sent);
		return page.locator("#obsGrid .obs-tile.offline").count();
	}).toBe(1);
	await expect(visibleTiles(page)).toHaveCount(1);
});

test("OBS scene plays the local camera without NINJAM delay and keeps it through roster changes", async ({ page }) => {
	const { state, announce } = await openObsScene(page, { users: ["aa-left", "zz-right"] });
	await announce({ cam_a: "aa-left", cam_m: "mm-local", cam_z: "zz-right" });
	await markTiles(page);
	const tileParams = view => new URL(page.frames().find(f => f.url().includes("view=" + view)).url()).searchParams;
	expect(tileParams("cam_m").get("buffer")).toBe("0");
	expect(tileParams("cam_a").get("buffer")).toBe("800");
	expect(tileParams("cam_m").get("chunkbufferadaptive")).toBe("0");
	state.users = ["aa-left"];
	state.revision = 2;
	await expect.poll(() => page.evaluate(() => vdoState.lastRosterRevision)).toBe("2");
	await page.waitForTimeout(700);
	expect(await markedTiles(page)).toEqual(["cam_a", "cam_m", "cam_z"]);
	expect(await page.evaluate(() => getDesiredBufferMs("mm-local"))).toBe(0);
});

test("copied OBS links opt in while guest links retain their original startup", async ({ page }) => {
	await page.goto(helperUrl());
	const guestFrame = await vdoFrame(page);
	const guestUrl = guestFrame.url();
	const obsUrl = await page.evaluate(() => buildObsUrl());
	expect(new URL(obsUrl).searchParams.get("obs")).toBe("1");
	await page.goto(obsUrl);
	expect(new URL((await vdoFrame(page)).url()).searchParams.get("scene")).toBe("0");
	await page.goto(helperUrl({ obs: "0", obsLayout: "tiles", hideFooter: "1" }));
	expect((await vdoFrame(page)).url()).toBe(guestUrl);
});

test("honors an explicit high-quality ceiling without lowering startup quality", async ({ page }) => {
	await page.goto(helperUrl({ cameraQuality: "1080p30-10000" }));
	const frame = await vdoFrame(page);
	const params = new URL(frame.url()).searchParams;
	expect(params.get("chunked")).toBe("2500");
	expect(params.get("quality")).toBe("0");
	expect(params.get("mfr")).toBe("30");
	expect(params.has("fps")).toBe(false);
	expect(params.get("maxvideobitrate")).toBe("10000");
	expect(params.get("chunkadaptceil")).toBe("10000");
});

test("keeps sync-safe adaptation when an operator requests a constrained start", async ({ page }) => {
	await page.goto(helperUrl({
		cameraQuality: "720p30",
		chunked: "300",
		chunkbitrate: "300",
		bitrate: "300",
		chunkadaptceil: "2500",
	}));
	const frame = await vdoFrame(page);
	const params = new URL(frame.url()).searchParams;
	expect(params.get("chunked")).toBe("300");
	expect(params.get("chunkadaptfloor")).toBe("60");
	expect(params.get("chunkadaptceil")).toBe("2500");
	expect(params.get("chunkadapt")).toBe("bitrate");
	expect(params.get("chunkadaptmaxdrop")).toBe("0");
	expect(params.get("chunkadaptresolution")).toBe("1");
});

test("updates capture and adaptive encoder limits when quality changes live", async ({ page }) => {
	await page.goto(helperUrl({ cameraQuality: "default" }));
	const frame = await vdoFrame(page);
	await page.selectOption("#vdoCameraQuality", "1080p30-10000");
	await expect.poll(async () => frame.evaluate(() => window.received.length)).toBeGreaterThan(0);
	const messages = await frame.evaluate(() => window.received);
	const liveEval = messages.find((message) => message && message.function === "eval" && String(message.value).includes("applyConstraints"));
	expect(liveEval).toBeTruthy();
	expect(liveEval.value).toContain("chunkadaptceil");
	expect(liveEval.value).toContain("updateVideoProfile");
	expect(liveEval.value).toContain("adaptation.target=cfg.bitrate");

	const applied = await frame.evaluate((source) => {
		window.session = {
			stats: {},
			chunkedRecorder: {
				adaptation: { target: 2500, lastChange: 0, forceKeyFrame: false },
				updateVideoProfile(width, height, ceiling, frameRate) {
					this.appliedProfile = { width, height, ceiling, frameRate };
				},
			},
		};
		window.errorlog = function () {};
		window.eval(source);
		return {
			bitrate: window.session.bitrate,
			chunkbitrate: window.session.chunkbitrate,
			ceiling: window.session.chunkadaptceil,
			target: window.session.chunkedRecorder.adaptation.target,
			statsTarget: window.session.stats.adjustBitrate,
			profile: window.session.chunkedRecorder.appliedProfile,
		};
	}, liveEval.value);
	expect(applied).toEqual({
		bitrate: 10000,
		chunkbitrate: 10000,
		ceiling: 10000,
		target: 10000,
		statsTarget: 10000,
		profile: { width: 1920, height: 1080, ceiling: 10000, frameRate: 30 },
	});
});

test("applies the exact NINJAM buffer and compensates measured video pipeline changes", async ({ page }) => {
	await page.addInitScript(() => {
		window.createdWebSockets = [];
		window.WebSocket = class MockWebSocket {
			constructor(url) {
				this.url = url;
				window.createdWebSockets.push(this);
				setTimeout(() => this.onopen && this.onopen(), 0);
			}
			close() {
				if (this.onclose) this.onclose();
			}
		};
	});
	await page.goto(helperUrl({ intervalSource: "ws://sync.test/intervals" }));
	const frame = await vdoFrame(page);
	const appFrame = frame.parentFrame();
	await expect.poll(() => appFrame.evaluate(() => window.createdWebSockets.length)).toBeGreaterThan(0);

	await frame.evaluate(() => {
		parent.postMessage({ streamIDs: { remote_stream: "tester" } }, "*");
	});
	await appFrame.evaluate(() => {
		window.createdWebSockets[0].onmessage({
			data: JSON.stringify({
				type: "videoTimecode",
				userId: "tester",
				interval: 42,
				timecode: 0,
				bufferCalculated: true,
				receiverBufferMs: 15962,
				receiverBufferFinal: true,
				serverRouteLatencyReady: true,
				serverRouteLatencyMs: 218,
			}),
		});
	});
	await frame.evaluate(() => {
		parent.postMessage({ streamIDs: { remote_stream: "tester" } }, "*");
	});
	await expect.poll(async () => frame.evaluate(() => {
		const updates = window.received.filter((message) => message && message.setBufferDelay === 15962);
		return updates.length;
	})).toBeGreaterThan(0);
	const initialUpdates = await frame.evaluate(() => window.received.filter((message) => message && message.setBufferDelay === 15962));
	expect(initialUpdates.every((message) => message.streamID === "remote_stream")).toBe(true);
	expect(initialUpdates.some((message) => "UUID" in message || "target" in message)).toBe(false);

	await frame.evaluate(() => {
		parent.postMessage({ streamID: "remote_stream", label: "tester", cameraSendLatencyMs: 218 }, "*");
	});
	await expect.poll(async () => frame.evaluate(() => {
		const updates = window.received.filter((message) => message && message.setBufferDelay === 15744);
		return updates.length;
	})).toBeGreaterThan(0);

	await frame.evaluate(() => {
		parent.postMessage({ streamID: "remote_stream", label: "tester", cameraSendLatencyMs: 900 }, "*");
	});
	await expect.poll(async () => frame.evaluate(() => {
		const updates = window.received.filter((message) => message && message.setBufferDelay === 15694);
		return updates.length;
	})).toBeGreaterThan(0);
});

test("does not reapply a stable buffer for every interval or duplicate refresh", async ({ page }) => {
	await page.addInitScript(() => {
		window.createdWebSockets = [];
		window.WebSocket = class MockWebSocket {
			constructor(url) {
				this.url = url;
				window.createdWebSockets.push(this);
				setTimeout(() => this.onopen && this.onopen(), 0);
			}
			close() {}
		};
	});
	await page.goto(helperUrl({ intervalSource: "ws://sync.test/intervals" }));
	const frame = await vdoFrame(page);
	const appFrame = frame.parentFrame();
	await expect.poll(() => appFrame.evaluate(() => window.createdWebSockets.length)).toBeGreaterThan(0);

	const sendInterval = (interval, extra = {}) => appFrame.evaluate(({ interval, extra }) => {
		window.createdWebSockets[0].onmessage({
			data: JSON.stringify({
				type: "videoTimecode",
				userId: "tester",
				interval,
				timecode: 0,
				bufferCalculated: true,
				receiverBufferMs: 800,
				receiverBufferFinal: true,
				...extra,
			}),
		});
	}, { interval, extra });

	await sendInterval(1);
	await frame.evaluate(() => parent.postMessage({ streamIDs: { remote_stream: "tester" } }, "*"));
	await expect.poll(() => frame.evaluate(() => window.received.filter((m) => m && m.setBufferDelay === 800).length)).toBeGreaterThan(0);
	await frame.evaluate(() => { window.received = []; });

	for (let interval = 2; interval <= 13; interval += 1) {
		await sendInterval(interval);
	}
	await page.waitForTimeout(500);
	expect(await frame.evaluate(() => window.received.filter((m) => m && "setBufferDelay" in m))).toEqual([]);

	// A transient payload without buffer state must not erase the last value or
	// cause a fallback/default command.
	await sendInterval(14, { receiverBufferMs: undefined });
	await page.waitForTimeout(500);
	expect(await frame.evaluate(() => window.received.filter((m) => m && "setBufferDelay" in m))).toEqual([]);

	await sendInterval(15, { refreshBuffer: true, bufferRefreshEventId: "refresh:tester:1" });
	await page.waitForTimeout(250);
	const refreshUpdates = await frame.evaluate(() => window.received.filter((m) => m && "setBufferDelay" in m));
	expect(refreshUpdates.length).toBeGreaterThan(0);
	expect(refreshUpdates.every((m) => m.setBufferDelay === 800)).toBe(true);
	await frame.evaluate(() => { window.received = []; });
	await sendInterval(15, { refreshBuffer: true, bufferRefreshEventId: "refresh:tester:1" });
	await page.waitForTimeout(500);
	expect(await frame.evaluate(() => window.received.filter((m) => m && "setBufferDelay" in m))).toEqual([]);
	await sendInterval(16, { receiverBufferMs: 16000, refreshBuffer: true, bufferRefreshEventId: "refresh:tester:2" });
	await page.waitForTimeout(250);
	expect(await frame.evaluate(() => window.received.filter((m) => m && "setBufferDelay" in m).map(m => m.setBufferDelay))).toEqual([16000]);
	await frame.evaluate(() => { window.received = []; });
	await sendInterval(17, { voiceChatMode: true });
	expect(await frame.evaluate(() => window.received.some(m => m && m.setBufferDelay === 0))).toBe(true);
});

test("recovers stable buffer state after a real HTTP-polling helper reload", async ({ page }) => {
	let interval = 1;
	await page.route("**/snapshot-intervals", async (route) => {
		await route.fulfill({
			status: 200,
			contentType: "application/json",
			body: JSON.stringify([{
				type: "videoTimecode",
				userId: "tester",
				interval: interval++,
				timecode: 0,
				bufferCalculated: true,
				receiverBufferMs: 800,
				receiverBufferFinal: true,
			}]),
		});
	});

	await page.goto(helperUrl({
		intervalSource: "http://127.0.0.1:8188/snapshot-intervals",
		intervalPollMs: "100",
	}));
	let frame = await vdoFrame(page);
	await frame.evaluate(() => parent.postMessage({ streamIDs: { remote_stream: "tester" } }, "*"));
	await expect.poll(() => frame.evaluate(() => window.received.filter((m) => m && m.setBufferDelay === 800).length)).toBeGreaterThan(0);
	await frame.evaluate(() => { window.received = []; });
	await page.waitForTimeout(500);
	expect(await frame.evaluate(() => window.received.filter((m) => m && "setBufferDelay" in m))).toEqual([]);

	await page.reload();
	frame = await vdoFrame(page);
	await frame.evaluate(() => parent.postMessage({ streamIDs: { remote_stream: "tester" } }, "*"));
	await expect.poll(() => frame.evaluate(() => window.received.filter((m) => m && m.setBufferDelay === 800).length)).toBeGreaterThan(0);
});

test("uses only uncontrollable WebRTC encode and decode latency", async ({ page }) => {
	await page.addInitScript(() => {
		window.createdWebSockets = [];
		window.WebSocket = class MockWebSocket {
			constructor(url) {
				this.url = url;
				window.createdWebSockets.push(this);
				setTimeout(() => this.onopen && this.onopen(), 0);
			}
			close() {}
		};
	});
	await page.goto(helperUrl({ intervalSource: "ws://sync.test/intervals" }));
	const frame = await vdoFrame(page);
	const appFrame = frame.parentFrame();
	await expect.poll(() => appFrame.evaluate(() => window.createdWebSockets.length)).toBeGreaterThan(0);
	await appFrame.evaluate(() => {
		window.createdWebSockets[0].onmessage({
			data: JSON.stringify({
				type: "videoTimecode",
				userId: "tester",
				interval: 1,
				timecode: 0,
				bufferCalculated: true,
				receiverBufferMs: 1000,
				receiverBufferFinal: true,
			}),
		});
	});
	await frame.evaluate(() => parent.postMessage({ streamIDs: { remote_stream: "tester" } }, "*"));
	await expect.poll(() => frame.evaluate(() => window.received.filter((m) => m && m.setBufferDelay === 1000).length)).toBeGreaterThan(0);
	await frame.evaluate(() => { window.received = []; });

	await frame.evaluate(() => {
		parent.postMessage({
			streamID: "remote_stream",
			label: "tester",
			totalEncodeTime: 0.2,
			framesEncoded: 10,
			totalDecodeTime: 0.3,
			totalProcessingDelay: 0.5,
			framesDecoded: 10,
		}, "*");
	});
	// totalProcessingDelay spans first-packet receipt through decode and therefore
	// includes the receiver jitter buffer controlled by setBufferDelay. It must not
	// replace or be added to the decoder-only measurement.
	await expect.poll(() => frame.evaluate(() => window.received.filter((m) => m && m.setBufferDelay === 950).length)).toBeGreaterThan(0);
	expect(await frame.evaluate(() => window.received.some((m) => m && (m.setBufferDelay === 930 || m.setBufferDelay === 900)))).toBe(false);
});

test("maps VDO quick-stat stream keys to decoder-only peer latency", async ({ page }) => {
	await page.addInitScript(() => {
		window.createdWebSockets = [];
		window.WebSocket = class MockWebSocket {
			constructor(url) {
				this.url = url;
				window.createdWebSockets.push(this);
				setTimeout(() => this.onopen && this.onopen(), 0);
			}
			close() {}
		};
	});
	await page.goto(helperUrl({ intervalSource: "ws://sync.test/intervals" }));
	const frame = await vdoFrame(page);
	const appFrame = frame.parentFrame();
	await expect.poll(() => appFrame.evaluate(() => window.createdWebSockets.length)).toBeGreaterThan(0);
	await appFrame.evaluate(() => {
		window.createdWebSockets[0].onmessage({
			data: JSON.stringify({
				type: "videoTimecode",
				userId: "tester",
				interval: 1,
				timecode: 0,
				bufferCalculated: true,
				receiverBufferMs: 1000,
				receiverBufferFinal: true,
			}),
		});
	});
	await frame.evaluate(() => parent.postMessage({ streamIDs: { remote_stream: "tester" } }, "*"));
	await expect.poll(() => frame.evaluate(() => window.received.filter((m) => m && m.setBufferDelay === 1000).length)).toBeGreaterThan(0);
	await frame.evaluate(() => { window.received = []; });

	await frame.evaluate(() => {
		parent.postMessage({
			stats: {
				streamID: "local_stream",
				inbound: {
					remote_stream: {
						chunked_mode_video: {
							decodeLatencyMs: 25,
							Jitter_Buffer_ms: 400,
							Added_Buffer_Delay_ms: 350,
							Total_Playout_Delay_ms: 800,
						},
					},
				},
			},
		}, "*");
	});

	await expect.poll(() => frame.evaluate(() => window.received.filter((m) => m && m.setBufferDelay === 975).length)).toBeGreaterThan(0);
	expect(await frame.evaluate(() => window.received.some((m) => m && (m.setBufferDelay === 600 || m.setBufferDelay === 200)))).toBe(false);

	await frame.evaluate(() => { window.received = []; });
	await frame.evaluate(() => {
		parent.postMessage({
			stats: {
				streamID: "local_stream",
				inbound: {
					remote_stream: { chunked_mode_video: { decodeLatencyMs: 28 } },
				},
			},
		}, "*");
	});
	await page.waitForTimeout(350);
	expect(await frame.evaluate(() => window.received.filter((m) => m && "setBufferDelay" in m))).toEqual([]);

	await frame.evaluate(() => {
		[80, 130, 180].forEach((decodeLatencyMs) => {
			parent.postMessage({
				stats: {
					streamID: "local_stream",
					inbound: {
						remote_stream: { chunked_mode_video: { decodeLatencyMs } },
					},
				},
			}, "*");
		});
	});
	await page.waitForTimeout(500);
	const debouncedUpdates = await frame.evaluate(() => window.received.filter((m) => m && "setBufferDelay" in m));
	expect(debouncedUpdates).toHaveLength(1);
	expect(debouncedUpdates[0].setBufferDelay).toBe(888);
});

test("reconnects user discovery after a websocket closes", async ({ page }) => {
	await page.addInitScript(() => {
		window.createdWebSockets = [];
		window.WebSocket = class MockWebSocket {
			constructor(url) {
				this.url = url;
				window.createdWebSockets.push(this);
				setTimeout(() => this.onopen && this.onopen(), 0);
			}
			close() {
				if (this.onclose) this.onclose();
			}
		};
	});
	await page.goto(helperUrl({ intervalSource: "ws://sync.test/intervals" }));
	await expect.poll(() => page.evaluate(() => window.createdWebSockets.length)).toBeGreaterThan(0);
	const initialCount = await page.evaluate(() => window.createdWebSockets.length);
	await page.evaluate(() => window.createdWebSockets[0].onclose());
	await expect.poll(() => page.evaluate(() => window.createdWebSockets.length)).toBeGreaterThan(initialCount);
});

test("broadcasts each native interval marker once over the VDO peer data channel", async ({ page }) => {
	await page.addInitScript(() => {
		window.createdWebSockets = [];
		window.WebSocket = class MockWebSocket {
			constructor(url) {
				this.url = url;
				window.createdWebSockets.push(this);
				setTimeout(() => this.onopen && this.onopen(), 0);
			}
			close() {}
		};
	});
	await page.goto(helperUrl({
		label: "local-user",
		vdoSyncUserKey: "local-user",
		intervalSource: "ws://sync.test/intervals",
	}));
	const frame = await vdoFrame(page);
	const appFrame = frame.parentFrame();
	await expect.poll(() => appFrame.evaluate(() => window.createdWebSockets.length)).toBeGreaterThan(0);
	await frame.evaluate(() => { window.received = []; });

	const marker = {
		type: "vdoPeerSyncTag",
		signalType: "intervalSyncTag",
		queuedAtWallClockMs: Date.now(),
		payload: {
			type: "intervalSyncTag",
			userId: "local-user",
			syncSessionId: "session-local",
			intervalIndex: 4,
			intervalAbsolute: 12,
			bpi: 16,
			beatIndex: 0,
			sendOffsetMs: 7,
			eventId: "intervalTag:local-user:1",
		},
	};
	await appFrame.evaluate((payload) => {
		window.createdWebSockets[0].onmessage({ data: JSON.stringify(payload) });
	}, marker);
	await expect.poll(() => frame.evaluate(() => window.received.filter((message) => message?.sendData?.ninjamPlusSync).length)).toBe(1);

	const sent = await frame.evaluate(() => window.received.find((message) => message?.sendData?.ninjamPlusSync));
	expect(sent.type).toBe("pcs");
	expect(sent.sendData.ninjamPlusSync.version).toBe(1);
	expect(sent.sendData.ninjamPlusSync.signalType).toBe("intervalSyncTag");
	expect(sent.sendData.ninjamPlusSync.payload.eventId).toBe(marker.payload.eventId);
	expect(sent.sendData.ninjamPlusSync.payload.sendOffsetMs).toBeGreaterThanOrEqual(marker.payload.sendOffsetMs);

	await appFrame.evaluate((payload) => {
		window.createdWebSockets[0].onmessage({ data: JSON.stringify(payload) });
	}, marker);
	await page.waitForTimeout(200);
	expect(await frame.evaluate(() => window.received.filter((message) => message?.sendData?.ninjamPlusSync).length)).toBe(1);
});

test("forwards received peer markers and targeted acknowledgements to native", async ({ page }) => {
	const forwarded = [];
	await page.route("**/vdo-peer-sync?**", async (route) => {
		forwarded.push(JSON.parse(route.request().postData()));
		await route.fulfill({ status: 204, body: "" });
	});
	await page.goto(helperUrl({ label: "Local User", vdoSyncUserKey: "local user" }));
	const frame = await vdoFrame(page);
	await frame.evaluate(() => {
		window.received = [];
		parent.postMessage({
			action: "guest-connected",
			streamID: "remote-stream",
			UUID: "remote-peer-uuid",
			value: { label: "Remote User" },
		}, "*");
	});

	const tagEnvelope = {
		version: 1,
		signalType: "intervalSyncTag",
		payload: {
			type: "intervalSyncTag",
			userId: "remote user",
			syncSessionId: "session-remote",
			intervalIndex: 4,
			intervalAbsolute: 9,
			bpi: 16,
			beatIndex: 0,
			sendOffsetMs: 10,
			eventId: "intervalTag:remote user:7",
		},
	};
	await frame.evaluate((ninjamPlusSync) => {
		parent.postMessage({ dataReceived: { ninjamPlusSync }, UUID: "remote-peer-uuid" }, "*");
	}, tagEnvelope);
	await expect.poll(() => forwarded.length).toBe(1);

	expect(forwarded[0].version).toBe(1);
	expect(forwarded[0].signalType).toBe("intervalSyncTag");
	expect(forwarded[0].sender).toBe("remote user");
	expect(forwarded[0].payload.vdoPeerReceivedWallClockMs).toEqual(expect.any(Number));
	const ack = await frame.evaluate(() => window.received.find((message) => message?.sendData?.ninjamPlusSync?.signalType === "intervalSyncAck"));
	expect(ack.type).toBe("pcs");
	expect(ack.UUID).toBe("remote-peer-uuid");
	expect(ack.sendData.ninjamPlusSync.payload.userId).toBe("local user");
	expect(ack.sendData.ninjamPlusSync.payload.targetUserId).toBe("remote user");
	expect(ack.sendData.ninjamPlusSync.payload.ackEventId).toBe(tagEnvelope.payload.eventId);

	await frame.evaluate((ninjamPlusSync) => {
		parent.postMessage({ dataReceived: { ninjamPlusSync }, UUID: "remote-peer-uuid" }, "*");
	}, tagEnvelope);
	await page.waitForTimeout(200);
	expect(forwarded).toHaveLength(1);

	const spoofedTag = structuredClone(tagEnvelope);
	spoofedTag.payload.userId = "another user";
	spoofedTag.payload.eventId = "intervalTag:another user:8";
	await frame.evaluate((ninjamPlusSync) => {
		parent.postMessage({ dataReceived: { ninjamPlusSync }, UUID: "remote-peer-uuid" }, "*");
	}, spoofedTag);
	await page.waitForTimeout(200);
	expect(forwarded).toHaveLength(1);

	const wrongTargetAck = {
		version: 1,
		signalType: "intervalSyncAck",
		payload: {
			type: "intervalSyncAck",
			userId: "remote user",
			targetUserId: "another user",
			ackEventId: "intervalTag:local user:3",
			eventId: "vdoPeerAck:remote user:3",
		},
	};
	await frame.evaluate((ninjamPlusSync) => {
		parent.postMessage({ dataReceived: { ninjamPlusSync }, UUID: "remote-peer-uuid" }, "*");
	}, wrongTargetAck);
	await page.waitForTimeout(200);
	expect(forwarded).toHaveLength(1);

	const targetedAck = structuredClone(wrongTargetAck);
	targetedAck.payload.targetUserId = "local user";
	await frame.evaluate((ninjamPlusSync) => {
		parent.postMessage({ dataReceived: { ninjamPlusSync }, UUID: "remote-peer-uuid" }, "*");
	}, targetedAck);
	await expect.poll(() => forwarded.length).toBe(2);
	expect(forwarded[1].version).toBe(1);
	expect(forwarded[1].signalType).toBe("intervalSyncAck");
	expect(forwarded[1].sender).toBe("remote user");
	expect(forwarded[1].payload.targetUserId).toBe("local user");
});

test("does not acknowledge a peer marker rejected by native", async ({ page }) => {
	await page.route("**/vdo-peer-sync?**", async (route) => {
		await route.fulfill({ status: 400, contentType: "application/json", body: JSON.stringify({ ok: false }) });
	});
	await page.goto(helperUrl({ label: "local-user", vdoSyncUserKey: "local-user" }));
	const frame = await vdoFrame(page);
	await frame.evaluate(() => { window.received = []; });
	await frame.evaluate(() => {
		parent.postMessage({
			dataReceived: {
				ninjamPlusSync: {
					version: 1,
					signalType: "intervalSyncTag",
					payload: {
						type: "intervalSyncTag",
						userId: "remote-user",
						intervalIndex: 1,
						bpi: 16,
						beatIndex: 0,
						eventId: "intervalTag:remote-user:rejected",
					},
				},
			},
			UUID: "remote-peer-uuid",
		}, "*");
	});
	await page.waitForTimeout(300);
	expect(await frame.evaluate(() => window.received.some((message) => message?.sendData?.ninjamPlusSync?.signalType === "intervalSyncAck"))).toBe(false);
});

test("shows a green peer light after bidirectional P2P sync produces a buffer", async ({ page }) => {
	await page.addInitScript(() => {
		window.createdWebSockets = [];
		window.WebSocket = class MockWebSocket {
			constructor(url) {
				this.url = url;
				window.createdWebSockets.push(this);
				setTimeout(() => this.onopen && this.onopen(), 0);
			}
			close() {}
		};
	});
	await page.goto(helperUrl({
		label: "local-user",
		vdoSyncUserKey: "local-user",
		intervalSource: "ws://sync.test/intervals",
	}));
	const frame = await vdoFrame(page);
	const appFrame = frame.parentFrame();
	await expect.poll(() => appFrame.evaluate(() => window.createdWebSockets.length)).toBeGreaterThan(0);
	await frame.evaluate(() => parent.postMessage({ streamIDs: { remote_stream: "remote-user" } }, "*"));
	await appFrame.evaluate(() => {
		window.createdWebSockets[0].onmessage({
			data: JSON.stringify({
				type: "videoTimecode",
				userId: "remote-user",
				interval: 3,
				timecode: 0,
				intervalMeasurementSeen: true,
				bufferCalculated: true,
				receiverBufferMs: 800,
				receiverBufferFinal: true,
				serverRouteLatencyReady: true,
				vdoPeerSyncReceived: true,
				vdoPeerSyncAcked: true,
				syncRoute: "VDO",
			}),
		});
	});
	const light = appFrame.locator(".peer-light.ok").first();
	await expect(light).toBeVisible();
	await expect(light).toHaveAttribute("aria-label", /p2p ok/);
	await expect(appFrame.locator(".peer-route").filter({ hasText: "VDO" }).first()).toBeVisible();
});

test("shows the successful sync route beside the outer page peer light", async ({ page }) => {
	await page.route("**/intervals", async (route) => {
		await route.fulfill({
			status: 200,
			contentType: "application/json",
			body: JSON.stringify([{
				type: "videoTimecode",
				userId: "route-user",
				userKey: "route-user",
				interval: 2,
				timecode: 0,
				intervalMeasurementSeen: true,
				bufferCalculated: true,
				receiverBufferMs: 700,
				receiverBufferFinal: true,
				syncRoute: "SIDE",
			}]),
		});
	});
	await page.goto(helperUrl());
	const routeBadge = page.locator("#peer-sync-route-route-user");
	await expect(routeBadge).toHaveText("SIDE");
	await expect(routeBadge).toBeVisible();
});

test("shows which sync message direction is missing beside a red light", async ({ page }) => {
	await page.route("**/intervals", async (route) => {
		await route.fulfill({
			status: 200,
			contentType: "application/json",
			body: JSON.stringify([
				{ type: "videoTimecode", userId: "missing-receive", interval: 1, syncMessageReceived: false, syncMessageAcked: true },
				{ type: "videoTimecode", userId: "missing-send", interval: 1, syncMessageReceived: true, syncMessageAcked: false },
				{ type: "videoTimecode", userId: "missing-both", interval: 1, syncMessageReceived: false, syncMessageAcked: false },
			]),
		});
	});
	await page.goto(helperUrl());
	await expect(page.locator("#peer-sync-route-missing-receive")).toHaveText("NO RCV MSG");
	await expect(page.locator("#peer-sync-route-missing-send")).toHaveText("NO SENT MSG");
	await expect(page.locator("#peer-sync-route-missing-both")).toHaveText("NO RCV / NO SENT");
});
