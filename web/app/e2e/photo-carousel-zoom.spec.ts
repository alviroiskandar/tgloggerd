// SPDX-License-Identifier: GPL-2.0-or-later
// The zoom of the profile photo carousel in a real browser at a
// desktop's width: the wheel about the cursor, Ctrl+wheel kept from the
// page, a drag that pans and does not step, a double click, the keys
// still stepping (left is newer) and starting fitted, and a drag from
// beside the photo that does not close it while a click there does.
import type { Locator, Page } from '@playwright/test';
import { test, expect } from './fixtures.ts';
import { doublePress } from './press.ts';

type Item = { id: number; url: string | null; video_url: string | null };

// A still photo that loads, not a user's last, opened from its photo
// change in the user's history once it has loaded; k is its index.
async function open(page: Page) {
	const rows = (await (await page.request.get('/api/page/users')).json()).props.rows as { id: number }[];
	for (const r of rows) {
		const res = await page.request.get(`/api/users/${r.id}/photos`);
		if (!res.ok()) continue;
		const items = (await res.json()).items as Item[];
		// The history's photo buttons, in order.
		const shown = ((await (await page.request.get(`/api/users/${r.id}/history?limit=500`)).json()).entries as { photo_id?: number }[]).filter((e) => e.photo_id !== undefined);
		const nth = shown.findIndex((e) => {
			const k = items.findIndex((x) => x.id === e.photo_id);
			const x = items[k];
			return k >= 0 && k < items.length - 1 && !!x?.url && !x.video_url && !x.url.includes('standin-gone-');
		});
		if (nth < 0) continue;
		const k = items.findIndex((x) => x.id === shown[nth]!.photo_id);
		await page.goto(`/users/${r.id}/history`);
		await page.locator('.a-timeline').getByRole('button', { name: /^Show this photo/ }).nth(nth).click();
		const box = page.getByRole('dialog', { name: /^Photos of / });
		const stage = box.locator('.a-carousel-stage');
		const img = stage.locator('img.a-carousel-img');
		await expect(box.locator('.a-carousel-count')).toContainText(`${k + 1} of ${items.length}`);
		await expect.poll(() => img.evaluate((i: HTMLImageElement) => i.complete && i.naturalWidth > 0)).toBe(true);
		await expect(box.getByRole('button', { name: 'Zoom in' })).toBeEnabled();
		return { box, stage, img, k, n: items.length };
	}
	throw new Error('no user with a still photo in the stand-in');
}

const view = (img: Locator) => img.evaluate((i) => {
	const m = /translate\((-?[\d.e-]+)px, (-?[\d.e-]+)px\) scale\(([\d.e-]+)\)/.exec(i.style.transform);
	return m ? { s: Number(m[3]), x: Number(m[1]), y: Number(m[2]) } : { s: 1, x: 0, y: 0 };
});
const scale = async (img: Locator) => (await view(img)).s;

test('zooms by the wheel about the cursor, pans by a drag, toggles by a double click, and the keys still step', async ({ page }) => {
	await page.setViewportSize({ width: 1280, height: 800 });
	const { box, stage, img, k, n } = await open(page);
	const count = box.locator('.a-carousel-count');
	await expect(box.getByRole('button', { name: 'Zoom out' })).toBeDisabled();
	const r0 = (await img.boundingBox())!;
	const p = { x: r0.x + r0.width * 0.3, y: r0.y + r0.height * 0.6 };
	await page.mouse.move(p.x, p.y);
	await page.mouse.wheel(0, -100);
	await expect.poll(() => scale(img)).toBeCloseTo(1.25);
	// The point under the cursor stayed there.
	const r1 = (await img.boundingBox())!;
	expect((p.x - r1.x) / r1.width).toBeCloseTo(0.3, 2);
	expect((p.y - r1.y) / r1.height).toBeCloseTo(0.6, 2);

	// Ctrl+wheel zooms the photo, never the page, also over the strip.
	await page.evaluate(() => addEventListener('wheel', (e) => { const w = window as unknown as { kept?: boolean[] }; w.kept = [...(w.kept ?? []), e.defaultPrevented]; }));
	await page.keyboard.down('Control');
	await page.mouse.wheel(0, -20);
	const strip = (await box.getByRole('group', { name: 'All photos' }).boundingBox())!;
	await page.mouse.move(strip.x + strip.width / 2, strip.y + strip.height / 2);
	await page.mouse.wheel(0, -20);
	await page.keyboard.up('Control');
	await expect.poll(() => page.evaluate(() => (window as unknown as { kept?: boolean[] }).kept)).toEqual([true, true]);
	expect(await scale(img)).toBeGreaterThan(1.25);
	expect(await page.evaluate(() => window.visualViewport?.scale ?? 1)).toBe(1);

	// A drag pans, and neither steps nor closes.
	const v1 = await view(img);
	const b = (await stage.boundingBox())!;
	const c = { x: b.x + b.width / 2, y: b.y + b.height / 2 };
	await page.mouse.move(c.x, c.y);
	await page.mouse.down();
	for (let k = 1; k <= 6; k++) await page.mouse.move(c.x + 25 * k, c.y);
	await page.mouse.up();
	const v2 = await view(img);
	expect(v2.s).toBe(v1.s);
	expect(v2.x).toBeGreaterThan(v1.x);
	await expect(count).toContainText(`${k + 1} of`);

	// 0 fits it again; a double click toggles 2.5x and back.
	await page.keyboard.press('0');
	await expect.poll(() => img.evaluate((i) => i.style.transform)).toBe('');
	await doublePress(page, 'mouse', p);
	await expect.poll(() => scale(img)).toBe(2.5);
	await doublePress(page, 'mouse', p);
	await expect.poll(() => img.evaluate((i) => i.style.transform)).toBe('');

	// Zoomed, the keys still step, older to the right, and the next photo
	// starts fitted; End and Home too.
	await box.getByRole('button', { name: 'Zoom in' }).click();
	await expect.poll(() => scale(img)).toBe(1.25);
	await page.keyboard.press('ArrowRight');
	await expect(count).toContainText(`${k + 2} of`);
	await expect(stage.locator('[style*="scale"]')).toHaveCount(0);
	await expect(box.getByRole('button', { name: 'Zoom out' })).toBeDisabled();
	await page.keyboard.press('End');
	await expect(count).toContainText(`${n} of`);
	await expect(box.getByRole('button', { name: 'Older photo' })).toBeDisabled();
	await page.keyboard.press('Home');
	await expect(count).toContainText(`1 of ${n}`);
	await expect(box.getByRole('button', { name: 'Newer photo' })).toBeDisabled();

	// A drag that starts beside the photo does not close the carousel; a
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
	await expect(box).toBeVisible();
	await page.mouse.click(beside!.x, beside!.y);
	await expect(box).toHaveCount(0);
});
