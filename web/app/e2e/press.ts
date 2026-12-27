// SPDX-License-Identifier: GPL-2.0-or-later
// A double click or double tap that does not depend on how fast the
// host is.
import type { Page } from '@playwright/test';

// Two presses at a point, 100 ms apart by their events' own timestamps.
// They are sent farther apart than a double press may take (300 ms, in
// src/ui/zoom.ts), as on a slow host, so only the timestamps make them
// one.
export async function doublePress(page: Page, by: 'mouse' | 'touch', at: { x: number; y: number }) {
	const cdp = await page.context().newCDPSession(page);
	const start = Date.now() / 1000;
	for (const n of [0, 1]) {
		const down = start + n * 0.1, up = down + 0.02;
		if (by === 'touch') {
			await cdp.send('Input.dispatchTouchEvent', { type: 'touchStart', touchPoints: [at], timestamp: down });
			await cdp.send('Input.dispatchTouchEvent', { type: 'touchEnd', touchPoints: [], timestamp: up });
		} else {
			const press = { ...at, button: 'left', clickCount: n + 1 } as const;
			await cdp.send('Input.dispatchMouseEvent', { ...press, type: 'mousePressed', buttons: 1, timestamp: down });
			await cdp.send('Input.dispatchMouseEvent', { ...press, type: 'mouseReleased', buttons: 0, timestamp: up });
		}
		if (n === 0) await page.waitForTimeout(400);
	}
	await cdp.detach();
}
