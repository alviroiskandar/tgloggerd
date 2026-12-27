// SPDX-License-Identifier: GPL-2.0-or-later
// The zoom of the chat's photo viewer in a real browser: the wheel about
// the cursor, Ctrl+wheel kept from the page, a drag that pans and does
// not step, a double click, the arrows still stepping and starting the
// next photo fitted, and a drag from beside the photo that does not
// close; at a phone's width a two-finger pinch, a one-finger pan and a
// double tap by CDP touch events.
import type { APIRequestContext, Locator, Page } from '@playwright/test';
import { test, expect } from './fixtures.ts';
import { doublePress } from './press.ts';

const G = -1001669109501;
type M = { message_id: number; content_type: string; album: unknown[]; media: { stored: boolean; url: string | null } | null; deleted_at: string | null };

// Opens the viewer at the newest stored photo of the chat's newest page,
// once the photo has loaded.
async function open(page: Page, request: APIRequestContext) {
	const w = await (await request.get(`/api/chats/group/${G}/messages?only=media&limit=30`, { headers: { cookie: 'tgd_as=superadmin' } })).json() as { messages: M[] };
	const msg = w.messages.filter((m) => m.content_type === 'photo' && !m.album.length && m.media!.stored && !m.deleted_at).at(-1)!;
	await page.goto(`/groups/${G}/chat`);
	await expect(page.locator('.a-livestate')).toBeVisible();
	await page.locator(`#m${msg.message_id}`).getByRole('link', { name: 'Photo' }).click();
	const viewer = page.getByRole('dialog', { name: 'Photos and videos' });
	const img = viewer.locator('.a-carousel-stage img.a-carousel-img');
	await expect(img).toHaveAttribute('src', msg.media!.url!);
	await expect.poll(() => img.evaluate((i: HTMLImageElement) => i.complete && i.naturalWidth > 0)).toBe(true);
	await expect(viewer.getByRole('button', { name: 'Zoom in' })).toBeEnabled();
	return { viewer, img, stage: viewer.locator('.a-carousel-stage') };
}

// The view the photo shows, from its transform.
const view = (img: Locator) => img.evaluate((i) => {
	const m = /translate\((-?[\d.e-]+)px, (-?[\d.e-]+)px\) scale\(([\d.e-]+)\)/.exec(i.style.transform);
	return m ? { s: Number(m[3]), x: Number(m[1]), y: Number(m[2]) } : { s: 1, x: 0, y: 0 };
});
const scale = async (img: Locator) => (await view(img)).s;
const at = (page: Page) => page.getByRole('group', { name: 'Photos and videos of the chat' }).evaluate((s) => [...s.querySelectorAll('button')].findIndex((b) => b.getAttribute('aria-current') === 'true'));
const pageScale = (page: Page) => page.evaluate(() => window.visualViewport?.scale ?? 1);

test('zooms by the wheel about the cursor, pans by a drag, toggles by a double click, and the arrows still step', async ({ page, request }) => {
	await page.setViewportSize({ width: 1280, height: 800 });
	const { viewer, img, stage } = await open(page, request);
	await expect(viewer.getByRole('button', { name: 'Zoom out' })).toBeDisabled();
	const r0 = (await img.boundingBox())!;
	const p = { x: r0.x + r0.width * 0.7, y: r0.y + r0.height * 0.4 };
	await page.mouse.move(p.x, p.y);
	await page.mouse.wheel(0, -100);
	await expect.poll(() => scale(img)).toBeCloseTo(1.25);
	// The point under the cursor stayed there.
	const r1 = (await img.boundingBox())!;
	expect((p.x - r1.x) / r1.width).toBeCloseTo(0.7, 2);
	expect((p.y - r1.y) / r1.height).toBeCloseTo(0.4, 2);

	// Ctrl+wheel (a trackpad's pinch) zooms the photo, never the page,
	// also over the strip.
	await page.evaluate(() => addEventListener('wheel', (e) => { (window as unknown as { kept: boolean[] }).kept = [...((window as unknown as { kept?: boolean[] }).kept ?? []), e.defaultPrevented]; }));
	await page.keyboard.down('Control');
	await page.mouse.wheel(0, -20);
	const strip = (await page.getByRole('group', { name: 'Photos and videos of the chat' }).boundingBox())!;
	await page.mouse.move(strip.x + strip.width / 2, strip.y + strip.height / 2);
	await page.mouse.wheel(0, -20);
	await page.keyboard.up('Control');
	await expect.poll(() => page.evaluate(() => (window as unknown as { kept?: boolean[] }).kept)).toEqual([true, true]);
	expect(await scale(img)).toBeGreaterThan(1.25);
	expect(await pageScale(page)).toBe(1);

	// A drag pans, and neither steps nor closes.
	const here = await at(page);
	const v1 = await view(img);
	const b = (await stage.boundingBox())!;
	const c = { x: b.x + b.width / 2, y: b.y + b.height / 2 };
	await page.mouse.move(c.x, c.y);
	await page.mouse.down();
	for (let k = 1; k <= 6; k++) await page.mouse.move(c.x - 25 * k, c.y);
	await page.mouse.up();
	const v2 = await view(img);
	expect(v2.s).toBe(v1.s);
	expect(v2.x).toBeLessThan(v1.x);
	await expect(viewer).toBeVisible();
	expect(await at(page)).toBe(here);

	// 0 fits it again; a double click toggles 2.5x and back.
	await page.keyboard.press('0');
	await expect.poll(() => img.evaluate((i) => i.style.transform)).toBe('');
	await doublePress(page, 'mouse', p);
	await expect.poll(() => scale(img)).toBe(2.5);
	await doublePress(page, 'mouse', p);
	await expect.poll(() => img.evaluate((i) => i.style.transform)).toBe('');

	// Zoomed, the arrow still steps, and the next photo starts fitted; a
	// double click on the arrow zooms nothing.
	await viewer.getByRole('button', { name: 'Zoom in' }).click();
	await expect.poll(() => scale(img)).toBe(1.25);
	await viewer.getByRole('button', { name: 'Older' }).dblclick();
	await expect.poll(() => at(page)).toBe(here - 2);
	await expect(stage.locator('[style*="scale"]')).toHaveCount(0);
	await expect(viewer.getByRole('button', { name: 'Zoom out' })).toBeDisabled();

	// A drag that starts beside the photo does not close the viewer; a
	// click there does.
	const beside = await stage.evaluate((s) => {
		const r = s.getBoundingClientRect();
		for (let y = r.top + 4; y < r.bottom; y += 8) for (let x = r.left + 4; x < r.right; x += 8) if (document.elementFromPoint(x, y) === s) return { x, y };
		return null;
	});
	expect(beside, 'a point of the stage beside the photo').not.toBeNull();
	await page.mouse.move(beside!.x, beside!.y);
	await page.mouse.down();
	for (let k = 1; k <= 5; k++) await page.mouse.move(beside!.x + 30 * k, beside!.y + 10 * k);
	await page.mouse.up();
	await expect(viewer).toBeVisible();
	await page.mouse.click(beside!.x, beside!.y);
	await expect(viewer).toHaveCount(0);
});

test('a trackpad\'s flick pans to its end, also when the page is busy in the middle of it', async ({ page, request }) => {
	const { viewer, img } = await open(page, request);
	for (let k = 0; k < 5; k++) await viewer.getByRole('button', { name: 'Zoom in' }).click();
	const r = (await img.boundingBox())!;
	const before = await view(img);
	const cdp = await page.context().newCDPSession(page);
	const start = Date.now() / 1000;
	// Stamped 16 ms apart, however fast the host sends them.
	const scroll = (deltaY: number, k: number) => cdp.send('Input.dispatchMouseEvent', { type: 'mouseWheel', x: r.x + r.width / 2, y: r.y + r.height / 2, deltaX: 0, deltaY, timestamp: start + 0.016 * k });
	for (const [k, d] of [3, 8, 20].entries()) await scroll(d, k);
	// Longer than the pause that ends a gesture (200 ms, in src/ui/zoom.ts).
	// The next event is as large as a mouse wheel's notch.
	const busy = page.evaluate(() => { const t = performance.now(); while (performance.now() - t < 500); });
	await Promise.all([busy, ...[80, 110, 90, 60, 20].map((d, k) => scroll(d, k + 3))]);
	await expect.poll(async () => (await view(img)).y).toBeLessThan(before.y - 31);
	expect(await scale(img)).toBe(before.s);
	await expect(viewer).toBeVisible();
});

test.describe('at a phone\'s width', () => {
	test.use({ viewport: { width: 390, height: 844 }, hasTouch: true, isMobile: true });

	test('a pinch zooms about the fingers, one finger pans without stepping, and a double tap fits it again', async ({ page, request }) => {
		const { viewer, img } = await open(page, request);
		const cdp = await page.context().newCDPSession(page);
		const touch = (type: 'touchStart' | 'touchMove' | 'touchEnd', touchPoints: { x: number; y: number; id?: number }[]) => cdp.send('Input.dispatchTouchEvent', { type, touchPoints });
		const r = (await img.boundingBox())!;
		const c = { x: r.x + r.width / 2, y: r.y + r.height / 2 };
		const here = await at(page);
		// Two fingers 60 px apart, spread to 180: three times.
		await touch('touchStart', [{ x: c.x - 30, y: c.y, id: 1 }, { x: c.x + 30, y: c.y, id: 2 }]);
		for (let k = 1; k <= 6; k++) await touch('touchMove', [{ x: c.x - 30 - 10 * k, y: c.y, id: 1 }, { x: c.x + 30 + 10 * k, y: c.y, id: 2 }]);
		await touch('touchEnd', []);
		await expect.poll(() => scale(img)).toBeCloseTo(3, 1);
		// About the point between the fingers, the photo's centre.
		const v = await view(img);
		expect(Math.abs(v.x)).toBeLessThan(2);
		expect(await at(page)).toBe(here);
		await expect(viewer).toBeVisible();
		expect(await pageScale(page)).toBe(1);

		// One finger sideways pans, and does not step.
		await touch('touchStart', [{ x: c.x + 100, y: c.y }]);
		for (let k = 1; k <= 5; k++) await touch('touchMove', [{ x: c.x + 100 - 40 * k, y: c.y }]);
		await touch('touchEnd', []);
		await expect.poll(async () => (await view(img)).x).toBeLessThan(-100);
		expect(await at(page)).toBe(here);

		// A double tap fits it again; fitted, a swipe steps.
		await doublePress(page, 'touch', c);
		await expect.poll(() => img.evaluate((i) => i.style.transform)).toBe('');
		await touch('touchStart', [{ x: 80, y: c.y }]);
		for (let k = 1; k <= 5; k++) await touch('touchMove', [{ x: 80 + 48 * k, y: c.y }]);
		await touch('touchEnd', []);
		await expect.poll(() => at(page)).toBe(here - 1);
	});
});
