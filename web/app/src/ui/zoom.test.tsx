// SPDX-License-Identifier: GPL-2.0-or-later
// @vitest-environment happy-dom
// The zoom of a viewer's photo: the arithmetic (the point under the
// cursor kept, 1x to 8x, the pan kept over the photo's fitted box), the
// wheel decided once per gesture, swipes only when fitted and by one
// pointer, the zoom keys, and a click beside versus a drag from beside.
import { afterEach, describe, expect, it, vi } from 'vitest';
import { useState } from 'react';
import { act, cleanup, createEvent, fireEvent, render, screen } from '@testing-library/react';
import { FITTED, MAX_ZOOM, WHEEL_PAUSE_MS, ZOOM_STEP, classifyWheel, clampView, mouseWheel, panBy, swipeOf, useBesideClick, useZoom, wheelFactor, wheelGesture, zoomAt, type Release, type Zoom } from './zoom.ts';

afterEach(() => { cleanup(); vi.useRealTimers(); });

const SIZE = { w: 400, h: 300 };
const px = (deltaY: number, deltaX = 0) => ({ deltaMode: 0, deltaX, deltaY, ctrlKey: false });

describe('the arithmetic', () => {
	it('keeps the photo\'s point under the cursor while zooming', () => {
		const p = { x: 100, y: 50 };
		const v = zoomAt(FITTED, 2, p, p, SIZE);
		expect(v).toEqual({ s: 2, x: -100, y: -50 });
		// The same point of the photo, (p - t) / s, before and after.
		const w = zoomAt(v, 3, p, p, SIZE);
		expect((p.x - w.x) / w.s).toBeCloseTo((p.x - v.x) / v.s);
		expect((p.y - w.y) / w.s).toBeCloseTo((p.y - v.y) / v.s);
	});

	it('keeps the scale from fitted to 8x, and fitted is centred', () => {
		expect(zoomAt(FITTED, 20, { x: 0, y: 0 }, { x: 0, y: 0 }, SIZE).s).toBe(MAX_ZOOM);
		expect(zoomAt({ s: 3, x: 200, y: -100 }, 0.5, { x: 50, y: 50 }, { x: 50, y: 50 }, SIZE)).toEqual(FITTED);
		expect(zoomAt({ s: 3, x: 200, y: -100 }, 1, { x: 50, y: 50 }, { x: 50, y: 50 }, SIZE)).toEqual(FITTED);
	});

	it('keeps the pan within the photo\'s fitted box', () => {
		// At 2x the photo may move half its fitted size each way.
		expect(clampView({ s: 2, x: 1000, y: -1000 }, SIZE)).toEqual({ s: 2, x: 200, y: -150 });
		expect(panBy({ s: 2, x: 190, y: 0 }, 50, 20, SIZE)).toEqual({ s: 2, x: 200, y: 20 });
		// Fitted, nothing moves.
		expect(panBy(FITTED, 50, -20, SIZE)).toEqual(FITTED);
		// Zooming out pulls the pan in.
		expect(zoomAt({ s: 4, x: 600, y: 0 }, 2, { x: 0, y: 0 }, { x: 0, y: 0 }, SIZE).x).toBe(200);
	});

	it('follows a pinch\'s fingers: the point between them stays between them', () => {
		const from = { x: 0, y: 0 }, to = { x: 30, y: 10 };
		const v = zoomAt(FITTED, 2, from, to, SIZE);
		expect(v).toEqual({ s: 2, x: 30, y: 10 });
	});
});

describe('the wheel', () => {
	it('tells a mouse wheel from a trackpad\'s scroll', () => {
		expect(mouseWheel({ deltaMode: 1, deltaX: 0, deltaY: 3, ctrlKey: false })).toBe(true);
		expect(mouseWheel(px(100))).toBe(true);
		expect(mouseWheel(px(-50))).toBe(true);
		expect(mouseWheel(px(49))).toBe(false);
		expect(mouseWheel(px(100, 2))).toBe(false);
		expect(wheelFactor(px(-100))).toBe(ZOOM_STEP);
		expect(wheelFactor(px(100))).toBe(1 / ZOOM_STEP);
		// A trackpad's pinch in small steps, and never more than a notch.
		expect(wheelFactor({ ...px(-4), ctrlKey: true })).toBeCloseTo(Math.exp(0.04));
		expect(wheelFactor({ ...px(-40), ctrlKey: true })).toBe(ZOOM_STEP);
	});

	it('decides once per gesture: a trackpad flick pans all the way', () => {
		const g = wheelGesture();
		let t = 1000;
		const kinds = [3, 8, 20, 60, 120, 80, 51, 12, 4, 1].map((d) => classifyWheel(g, px(d), t += 16));
		expect(kinds.every((k) => k === 'pan')).toBe(true);
		// Ctrl+wheel zooms in its middle, and leaves the choice alone.
		expect(classifyWheel(g, { ...px(100), ctrlKey: true }, t += 16)).toBe('zoom');
		expect(classifyWheel(g, px(100), t += 16)).toBe('pan');
		// After a pause, a notch is decided afresh, and its gesture keeps it.
		expect(classifyWheel(g, px(100), t += WHEEL_PAUSE_MS + 1)).toBe('zoom');
		expect(classifyWheel(g, px(4), t += 16)).toBe('zoom');
		expect(classifyWheel(g, px(4), t += WHEEL_PAUSE_MS + 1)).toBe('pan');
	});
});

describe('swipes', () => {
	const r = (o: Partial<Release>): Release => ({ dx: -120, dy: 10, moved: true, single: true, fitted: true, ...o });
	it('are one pointer, fitted all along, mostly sideways and long enough', () => {
		expect(swipeOf(r({}), 50)).toBe(-1);
		expect(swipeOf(r({ dx: 120 }), 50)).toBe(1);
		expect(swipeOf(r({ dx: 40 }), 50)).toBe(0);
		expect(swipeOf(r({ fitted: false }), 50)).toBe(0);
		expect(swipeOf(r({ single: false }), 50)).toBe(0);
		expect(swipeOf(r({ dx: 80, dy: 120 }), 50)).toBe(0);
		expect(swipeOf(null, 50)).toBe(0);
	});
});

// A stage 1000x800 at the page's corner, the photo 400x300 fitted in
// its middle (centre 500, 400).
let z: Zoom;
let released: (Release | null)[] = [];
function Harness({ k, on }: { k: number; on: boolean }) {
	const [stage, setStage] = useState<HTMLDivElement | null>(null);
	const [img, setImg] = useState<HTMLImageElement | null>(null);
	z = useZoom({ stage, img: on ? img : null, resetKey: k });
	return (
		<>
			<button type="button" onClick={z.zoomOut} disabled={!z.canZoomOut}>Zoom out</button>
			<button type="button" onClick={z.zoomIn} disabled={!z.canZoomIn}>Zoom in</button>
			<div data-testid="stage" ref={setStage} onPointerDown={z.onPointerDown} onPointerMove={z.onPointerMove} onPointerUp={(e) => released.push(z.onPointerUp(e))} onPointerCancel={z.onPointerCancel}>
				<img ref={(el) => { if (el) geometry(el); setImg(el); }} alt="Photo" style={z.style} />
				<button type="button">Newer</button>
			</div>
		</>
	);
}
function geometry(img: HTMLElement) {
	for (const [k, v] of Object.entries({ offsetWidth: 400, offsetHeight: 300, offsetLeft: 300, offsetTop: 250 })) Object.defineProperty(img, k, { configurable: true, value: v });
}
function mount(on = true) {
	released = [];
	const r = render(<Harness k={0} on={on} />);
	const stage = screen.getByTestId('stage');
	stage.getBoundingClientRect = () => ({ left: 0, top: 0, width: 1000, height: 800, right: 1000, bottom: 800, x: 0, y: 0, toJSON: () => ({}) });
	return { ...r, stage, img: screen.getByRole('img', { name: 'Photo' }) };
}
// The view the img shows.
function shown(img: HTMLElement) {
	const m = /translate\((-?[\d.e-]+)px, (-?[\d.e-]+)px\) scale\(([\d.e-]+)\)/.exec(img.style.transform);
	return m ? { s: Number(m[3]), x: Number(m[1]), y: Number(m[2]) } : FITTED;
}
// happy-dom's WheelEvent takes no modifier keys, position or time: set
// here, the time to now unless `t` says when it happened.
function wheel(el: Element, o: { t?: number; deltaY?: number; deltaX?: number; deltaMode?: number; ctrlKey?: boolean; clientX?: number; clientY?: number }) {
	const e = new WheelEvent('wheel', { bubbles: true, cancelable: true, deltaMode: o.deltaMode ?? 0, deltaX: o.deltaX ?? 0, deltaY: o.deltaY ?? 0 });
	for (const [k, v] of Object.entries({ timeStamp: o.t ?? Date.now(), ctrlKey: o.ctrlKey ?? false, clientX: o.clientX ?? 500, clientY: o.clientY ?? 400 })) Object.defineProperty(e, k, { value: v });
	let r = true;
	act(() => { r = el.dispatchEvent(e); });
	return r;
}
const ptr = (type: 'pointerDown' | 'pointerMove' | 'pointerUp', el: Element, x: number, y: number, id = 1, target: Element = el) => fireEvent[type](target, { pointerId: id, isPrimary: id === 1, clientX: x, clientY: y });
// A click or tap at (600, 400), let go at `t` by the event's own clock.
function press(target: Element, t: number) {
	const at = { pointerId: 1, isPrimary: true, clientX: 600, clientY: 400 };
	for (const make of [createEvent.pointerDown, createEvent.pointerUp]) {
		const e = make(target, at);
		Object.defineProperty(e, 'timeStamp', { value: t });
		fireEvent(target, e);
	}
}

describe('useZoom', () => {
	it('zooms by a mouse wheel about the cursor, and pans by a trackpad only when zoomed', () => {
		vi.useFakeTimers();
		const { stage, img } = mount();
		// A trackpad's scroll when fitted: nothing, and not the page either.
		expect(wheel(stage, { deltaY: 10 })).toBe(false);
		expect(shown(img)).toEqual(FITTED);
		act(() => { vi.advanceTimersByTime(WHEEL_PAUSE_MS + 1); });
		// A notch over (600, 450): 100 px right and 50 down of the centre.
		wheel(stage, { deltaY: -100, clientX: 600, clientY: 450 });
		const v = shown(img);
		expect(v.s).toBeCloseTo(ZOOM_STEP);
		expect((100 - v.x) / v.s).toBeCloseTo(100);
		expect((50 - v.y) / v.s).toBeCloseTo(50);
		act(() => { vi.advanceTimersByTime(WHEEL_PAUSE_MS + 1); });
		// A trackpad flick now pans all the way, its large events too.
		const before = shown(img);
		for (const d of [4, 10, 60, 90, 55, 8]) { wheel(stage, { deltaY: d }); act(() => { vi.advanceTimersByTime(16); }); }
		const after = shown(img);
		expect(after.s).toBe(before.s);
		expect(after.y).toBeLessThan(before.y);
	});

	it('keeps panning by a flick the page was too busy to handle in time, and tells a pause handled late', () => {
		vi.useFakeTimers();
		const { stage, img } = mount();
		fireEvent.click(screen.getByRole('button', { name: 'Zoom in' }));
		const s = shown(img).s;
		// 16 ms apart; the page is busy for 400 ms before the fourth.
		[4, 20, 60, 120, 110, 60].forEach((deltaY, k) => {
			if (k === 3) vi.advanceTimersByTime(400);
			wheel(stage, { deltaY, t: 1000 + 16 * k });
		});
		expect(shown(img).s).toBe(s);
		expect(shown(img).y).toBeLessThan(0);
		// A notch after a real pause zooms, though handled right after.
		wheel(stage, { deltaY: -100, t: 1080 + WHEEL_PAUSE_MS + 1 });
		expect(shown(img).s).toBeCloseTo(s * ZOOM_STEP);
	});

	it('zooms by Ctrl+wheel always, and keeps a wheel from the page also when nothing zooms', () => {
		const { stage, img, rerender } = mount();
		wheel(stage, { deltaY: -4, ctrlKey: true });
		expect(shown(img).s).toBeGreaterThan(1);
		rerender(<Harness k={0} on={false} />);
		expect(img.style.transform).toBe('');
		expect(wheel(stage, { deltaY: -4, ctrlKey: true })).toBe(false);
		expect(img.style.transform).toBe('');
	});

	it('zooms by the buttons and keys about the centre, disabled at the ends and when nothing zooms', () => {
		const { img, rerender } = mount();
		const zin = screen.getByRole('button', { name: 'Zoom in' }) as HTMLButtonElement;
		const zout = screen.getByRole('button', { name: 'Zoom out' }) as HTMLButtonElement;
		expect(zout.disabled).toBe(true);
		fireEvent.click(zin);
		expect(shown(img)).toEqual({ s: ZOOM_STEP, x: 0, y: 0 });
		expect(zout.disabled).toBe(false);
		const key = (k: string, o: Partial<KeyboardEventInit> = {}) => { let took = false; act(() => { took = z.onKey(new KeyboardEvent('keydown', { key: k, ...o })); }); return took; };
		expect(key('+', { shiftKey: true })).toBe(true);
		expect(key('=')).toBe(true);
		expect(shown(img).s).toBeCloseTo(ZOOM_STEP ** 3);
		expect(key('-')).toBe(true);
		expect(shown(img).s).toBeCloseTo(ZOOM_STEP ** 2);
		// The browser's own Ctrl + stays its own.
		expect(key('=', { ctrlKey: true })).toBe(false);
		// Shift+arrows pan while zoomed; plain arrows are the caller's.
		expect(key('ArrowLeft', { shiftKey: true })).toBe(true);
		expect(shown(img).x).toBeGreaterThan(0);
		expect(key('ArrowLeft')).toBe(false);
		for (let n = 0; n < 20; n++) fireEvent.click(zin);
		expect(shown(img).s).toBe(MAX_ZOOM);
		expect(zin.disabled).toBe(true);
		expect(key('0')).toBe(true);
		expect(shown(img)).toEqual(FITTED);
		expect(key('ArrowLeft', { shiftKey: true })).toBe(false);
		rerender(<Harness k={0} on={false} />);
		expect(zin.disabled).toBe(true);
		expect(key('+')).toBe(false);
	});

	it('starts fitted again when the reset key changes', () => {
		const { img, rerender } = mount();
		fireEvent.click(screen.getByRole('button', { name: 'Zoom in' }));
		expect(z.fitted).toBe(false);
		rerender(<Harness k={1} on />);
		expect(z.fitted).toBe(true);
		expect(img.style.transform).toBe('');
	});

	it('pans a zoomed photo by a drag, which is no swipe', () => {
		const { stage, img } = mount();
		fireEvent.click(screen.getByRole('button', { name: 'Zoom in' }));
		ptr('pointerDown', stage, 500, 400, 1, img);
		ptr('pointerMove', stage, 450, 380);
		ptr('pointerMove', stage, 380, 380);
		expect(shown(img)).toEqual({ s: ZOOM_STEP, x: -50, y: -20 });
		ptr('pointerUp', stage, 380, 380);
		expect(released.at(-1)).toMatchObject({ dx: -120, moved: true, single: true, fitted: false });
		expect(swipeOf(released.at(-1)!, 50)).toBe(0);
	});

	it('pans by the main button only, and stops when a mouse was let go elsewhere', () => {
		const { stage, img } = mount();
		fireEvent.click(screen.getByRole('button', { name: 'Zoom in' }));
		const m = (type: 'pointerDown' | 'pointerMove', x: number, button: number, buttons: number) => fireEvent[type](img, { pointerId: 1, isPrimary: true, pointerType: 'mouse', clientX: x, clientY: 400, button, buttons });
		m('pointerDown', 500, 2, 2);
		m('pointerMove', 450, -1, 2);
		expect(shown(img)).toEqual({ s: ZOOM_STEP, x: 0, y: 0 });
		m('pointerDown', 500, 0, 1);
		m('pointerMove', 480, -1, 1);
		expect(shown(img).x).toBe(-20);
		// Its release went to a menu: the bare cursor moves nothing.
		m('pointerMove', 470, -1, 0);
		m('pointerMove', 400, -1, 0);
		expect(shown(img).x).toBe(-20);
		expect(stage).toBeTruthy();
	});

	it('reports a fitted drag as a swipe, but not one that zoomed by a pinch on the way', () => {
		const { stage, img } = mount();
		ptr('pointerDown', stage, 600, 400);
		ptr('pointerMove', stage, 450, 400);
		ptr('pointerUp', stage, 450, 400);
		expect(swipeOf(released.at(-1)!, 50)).toBe(-1);
		expect(shown(img)).toEqual(FITTED);
		// Two fingers apart and back together, ending fitted.
		ptr('pointerDown', stage, 450, 400, 1);
		ptr('pointerDown', stage, 550, 400, 2);
		ptr('pointerMove', stage, 350, 400, 1);
		ptr('pointerMove', stage, 650, 400, 2);
		expect(shown(img).s).toBeCloseTo(3);
		// The point between the fingers stays between them.
		expect(shown(img).x).toBeCloseTo(0);
		ptr('pointerMove', stage, 500, 400, 1);
		ptr('pointerMove', stage, 520, 400, 2);
		expect(shown(img)).toEqual(FITTED);
		ptr('pointerUp', stage, 520, 400, 2);
		expect(released.at(-1)).toBeNull();
		ptr('pointerUp', stage, 300, 400, 1);
		expect(released.at(-1)).toMatchObject({ single: false });
		expect(swipeOf(released.at(-1)!, 50)).toBe(0);
	});

	it('pans on with the finger left after a pinch', () => {
		const { stage, img } = mount();
		ptr('pointerDown', stage, 450, 400, 1);
		ptr('pointerDown', stage, 550, 400, 2);
		ptr('pointerMove', stage, 400, 400, 1);
		ptr('pointerMove', stage, 600, 400, 2);
		expect(shown(img).s).toBeCloseTo(2);
		ptr('pointerUp', stage, 600, 400, 2);
		const at = shown(img);
		ptr('pointerMove', stage, 360, 380, 1);
		expect(shown(img)).toEqual({ s: at.s, x: at.x - 40, y: at.y - 20 });
	});

	it('toggles fitted and 2.5x by a double click on the photo only', () => {
		const { stage, img } = mount();
		let t = 1000;
		const click = (target: Element) => { press(target, t); t += 100; };
		click(img);
		expect(shown(img)).toEqual(FITTED);
		click(img);
		expect(shown(img).s).toBe(2.5);
		// About the point clicked, 100 px right of the centre.
		expect((100 - shown(img).x) / 2.5).toBeCloseTo(100);
		click(img);
		click(img);
		expect(shown(img)).toEqual(FITTED);
		// Two quick clicks on a control or beside the photo do not zoom.
		const nav = screen.getByRole('button', { name: 'Newer' });
		click(nav);
		click(nav);
		click(stage);
		click(stage);
		expect(shown(img)).toEqual(FITTED);
	});

	it('tells a double click by when the presses happened, not by when a busy page handled them', () => {
		vi.useFakeTimers();
		const { img } = mount();
		// 100 ms apart, the second handled 900 ms after the first.
		press(img, 1000);
		vi.advanceTimersByTime(900);
		press(img, 1100);
		expect(shown(img).s).toBe(2.5);
		// Two single clicks, handled right after each other.
		press(img, 5000);
		press(img, 5400);
		expect(shown(img).s).toBe(2.5);
	});
});

describe('useBesideClick', () => {
	function Box({ close }: { close: () => void }) {
		const b = useBesideClick(close);
		return <div data-testid="box" {...b}><img alt="Photo" /></div>;
	}
	const tap = (el: Element, from: [number, number], to: [number, number], at: Element = el) => {
		fireEvent.pointerDown(at, { pointerId: 1, isPrimary: true, clientX: from[0], clientY: from[1] });
		fireEvent.pointerUp(at, { pointerId: 1, isPrimary: true, clientX: to[0], clientY: to[1] });
		fireEvent.click(at, { clientX: to[0], clientY: to[1] });
	};

	it('closes on a click beside the photo, never at the end of a drag from beside or a press on the photo', () => {
		const close = vi.fn();
		render(<Box close={close} />);
		const box = screen.getByTestId('box');
		tap(box, [10, 10], [10, 10]);
		expect(close).toHaveBeenCalledTimes(1);
		tap(box, [10, 10], [14, 13]);
		expect(close).toHaveBeenCalledTimes(2);
		// A drag that starts beside.
		tap(box, [10, 10], [200, 10]);
		expect(close).toHaveBeenCalledTimes(2);
		tap(box, [10, 10], [10, 10], screen.getByRole('img'));
		expect(close).toHaveBeenCalledTimes(2);
		// Two fingers down beside: a pinch, not a click.
		fireEvent.pointerDown(box, { pointerId: 1, isPrimary: true, clientX: 10, clientY: 10 });
		fireEvent.pointerDown(box, { pointerId: 2, clientX: 40, clientY: 10 });
		fireEvent.pointerUp(box, { pointerId: 2, clientX: 40, clientY: 10 });
		fireEvent.pointerUp(box, { pointerId: 1, clientX: 10, clientY: 10 });
		fireEvent.click(box);
		expect(close).toHaveBeenCalledTimes(2);
	});
});
