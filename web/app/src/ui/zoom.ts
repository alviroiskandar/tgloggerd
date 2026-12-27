// SPDX-License-Identifier: GPL-2.0-or-later
// Zoom and pan of one photo on a viewer's stage, as Telegram Desktop's:
// the wheel, Ctrl+wheel (a trackpad's pinch), a two-finger pinch, the
// keys + = - 0, buttons and a double click or tap zoom from fitted (1x)
// to 8x, the point under the cursor or between the fingers kept still;
// a drag, a trackpad's two-finger scroll and Shift+arrows pan a zoomed
// photo, never past where it covers what it covered fitted.
//
// Viewer-neutral: the caller owns stepping and closing. It passes the
// stage, the photo's img once it has loaded (null for anything that
// must not zoom), and a key that resets the zoom when it changes; a
// release tells it whether the gesture may count as a swipe. The rule
// for a click beside the photo is useBesideClick, below.
import { useCallback, useEffect, useMemo, useRef, useState, type CSSProperties, type RefObject, type MouseEvent as RMouseEvent, type PointerEvent as RPointerEvent } from 'react';

export const MIN_ZOOM = 1;
export const MAX_ZOOM = 8;
// A wheel notch, a key or a button press.
export const ZOOM_STEP = 1.25;
// A double click or tap toggles fitted and this.
export const DOUBLE_ZOOM = 2.5;
// A pause in wheel events that ends a wheel gesture.
export const WHEEL_PAUSE_MS = 200;
// A press that moves less than this is a click or a tap.
export const MOVE_PX = 6;
export const PAN_STEP = 80;
const DOUBLE_TAP_MS = 300;
const DOUBLE_TAP_PX = 30;
const EPS = 1e-3;

export type View = { s: number; x: number; y: number };
export type Size = { w: number; h: number };
export type Point = { x: number; y: number };
export const FITTED: View = { s: 1, x: 0, y: 0 };

const clamp = (v: number, lo: number, hi: number) => Math.min(hi, Math.max(lo, v));

// The scale within its limits, the pan within the photo's own fitted
// box: a zoomed photo always covers what it covered fitted (so also the
// stage's centre), every part of it can be brought there, and the pan
// shrinks to none as the zoom returns to fitted. The view is a CSS
// translate(x, y) scale(s) about the photo's centre; size is its fitted
// size.
export function clampView(v: View, size: Size): View {
	const s = clamp(v.s, MIN_ZOOM, MAX_ZOOM);
	const mx = ((s - 1) * size.w) / 2, my = ((s - 1) * size.h) / 2;
	// + 0: no -0 from the clamp.
	return { s, x: clamp(v.x, -mx, mx) + 0, y: clamp(v.y, -my, my) + 0 };
}

// The view at scale s that has the photo's point under `from` (relative
// to the photo's fitted centre) under `to`: a pinch's fingers, or with
// from = to the cursor of a wheel.
export function zoomAt(v: View, s: number, from: Point, to: Point, size: Size): View {
	const t = clamp(s, MIN_ZOOM, MAX_ZOOM);
	if (t - MIN_ZOOM < EPS) return FITTED;
	return clampView({ s: t, x: to.x - ((from.x - v.x) * t) / v.s, y: to.y - ((from.y - v.y) * t) / v.s }, size);
}

export const panBy = (v: View, dx: number, dy: number, size: Size): View => clampView({ s: v.s, x: v.x + dx, y: v.y + dy }, size);

export type WheelLike = { deltaMode: number; deltaX: number; deltaY: number; ctrlKey: boolean };

// A wheel event's deltas in pixels.
export function wheelPx(e: WheelLike): Point {
	const k = e.deltaMode === 1 ? 16 : e.deltaMode === 2 ? 800 : 1;
	return { x: e.deltaX * k, y: e.deltaY * k };
}

// Whether a wheel event looks like a mouse wheel's notch rather than a
// trackpad's two-finger scroll: lines or pages, or a large step straight
// up or down.
export const mouseWheel = (e: WheelLike) => e.deltaMode !== 0 || (Math.abs(e.deltaY) >= 50 && e.deltaX === 0);

// The zoom of one wheel event: a notch steps, a trackpad's pinch
// (Ctrl+wheel in small steps) follows the fingers.
export function wheelFactor(e: WheelLike): number {
	if (mouseWheel(e)) return e.deltaY < 0 ? ZOOM_STEP : e.deltaY > 0 ? 1 / ZOOM_STEP : 1;
	return clamp(Math.exp(-wheelPx(e).y * 0.01), 1 / ZOOM_STEP, ZOOM_STEP);
}

// What a wheel gesture does, decided once per gesture: a trackpad's
// flick sends single large events in the middle of it. Ctrl+wheel
// always zooms and leaves the choice alone; a plain wheel event after a
// pause of WHEEL_PAUSE_MS since the last one is classified afresh, and
// the rest of its gesture follows it.
export type WheelGesture = { kind: 'zoom' | 'pan' | null; last: number };
export const wheelGesture = (): WheelGesture => ({ kind: null, last: -Infinity });
export function classifyWheel(g: WheelGesture, e: WheelLike, now: number): 'zoom' | 'pan' {
	if (e.ctrlKey) return 'zoom';
	if (!g.kind || now - g.last > WHEEL_PAUSE_MS) g.kind = mouseWheel(e) ? 'zoom' : 'pan';
	g.last = now;
	return g.kind;
}

// What a press on the stage was, once all its pointers are up. single:
// one pointer from start to end; fitted: the photo was fitted all along.
export type Release = { dx: number; dy: number; moved: boolean; single: boolean; fitted: boolean };

// The direction of a swipe (-1 leftwards, 1 rightwards, 0 none): only
// one finger or the mouse, fitted throughout, mostly sideways and
// farther than min.
export function swipeOf(r: Release | null, min: number): -1 | 0 | 1 {
	if (!r || !r.single || !r.fitted || Math.abs(r.dx) <= Math.abs(r.dy) || Math.abs(r.dx) <= min) return 0;
	return r.dx < 0 ? -1 : 1;
}

// Presses on these are their own: a video's controls seek by a drag.
// A press on a button or a link still swipes (a video's play button
// covers its item), and is captured only once it drags, so its click
// stays.
const OWN = 'video, input, select, textarea';
const own = (t: EventTarget | null) => t instanceof Element && !!t.closest(OWN);

type Gesture = {
	start: Point;
	single: boolean;
	fitted: boolean;
	moved: boolean;
	onImg: boolean;
	// What moves are measured from: the pointers and the view when the
	// number of pointers last changed.
	base: { pts: Point[]; v: View };
};

const dist = (a: Point, b: Point) => Math.hypot(a.x - b.x, a.y - b.y);
const mid = (a: Point, b: Point) => ({ x: (a.x + b.x) / 2, y: (a.y + b.y) / 2 });

function reducedMotion() {
	return typeof matchMedia === 'function' && matchMedia('(prefers-reduced-motion: reduce)').matches;
}

export type Zoom = {
	// A photo shown that zooms.
	enabled: boolean;
	// Not zoomed: a swipe may step.
	fitted: boolean;
	canZoomIn: boolean;
	canZoomOut: boolean;
	zoomIn: () => void;
	zoomOut: () => void;
	reset: () => void;
	// For the img: the transform (nothing when fitted).
	style: CSSProperties | undefined;
	// For the stage element; onPointerUp tells what the press was.
	onPointerDown: (e: RPointerEvent) => void;
	onPointerMove: (e: RPointerEvent) => void;
	onPointerUp: (e: RPointerEvent) => Release | null;
	onPointerCancel: (e: RPointerEvent) => void;
	// The zoom keys only (+ = - 0, Shift+arrows while zoomed); true when
	// it took the key, so the caller prevents its default.
	onKey: (e: KeyboardEvent) => boolean;
};

// The zoom of the photo `img` on `stage`, back to fitted whenever
// resetKey or img changes. The stage's wheel listener is not passive, so
// a wheel or a trackpad's pinch on it never scrolls or zooms the page,
// also while nothing zooms.
export function useZoom({ stage, img, resetKey }: { stage: HTMLElement | null; img: HTMLElement | null; resetKey: unknown }): Zoom {
	const enabled = !!img;
	const [view, setViewState] = useState<{ v: View; anim: boolean }>({ v: FITTED, anim: false });
	// The live view, as several events may come before a render.
	const live = useRef<View>(FITTED);
	const ptrs = useRef(new Map<number, Point>());
	const g = useRef<Gesture | null>(null);
	const tap = useRef<{ t: number; p: Point } | null>(null);
	const wheel = useRef(wheelGesture());
	const [seen, setSeen] = useState({ resetKey, img });
	if (seen.resetKey !== resetKey || seen.img !== img) {
		setSeen({ resetKey, img });
		setViewState({ v: FITTED, anim: false });
		live.current = FITTED;
		tap.current = null;
		// A step ends the press; a photo that loads in the middle of one
		// (a swipe begun while it loaded) only starts it from fitted.
		if (seen.resetKey !== resetKey) {
			g.current = null;
			ptrs.current.clear();
		} else if (g.current) g.current.base = { pts: [...ptrs.current.values()].slice(0, 2), v: FITTED };
	}
	const els = useRef({ stage, img });
	els.current = { stage, img };

	// The photo's fitted size and centre on the page. offset* ignore the
	// transform (a bounding rect would be mid-transition); they count from
	// the stage, which is positioned.
	const measure = useCallback(() => {
		const { stage: s, img: i } = els.current;
		if (!s || !i) return null;
		let x = 0, y = 0;
		for (let e: HTMLElement | null = i; e && e !== s; e = e.offsetParent as HTMLElement | null) { x += e.offsetLeft; y += e.offsetTop; }
		const r = s.getBoundingClientRect();
		const size = { w: i.offsetWidth, h: i.offsetHeight };
		return { size, c: { x: r.left + s.clientLeft + x + size.w / 2, y: r.top + s.clientTop + y + size.h / 2 } };
	}, []);
	const set = useCallback((v: View, anim: boolean) => {
		live.current = v;
		setViewState({ v, anim });
	}, []);
	// Zoom by f about a point on the page, else the stage's centre.
	const zoomBy = useCallback((f: number, at: Point | null, anim: boolean) => {
		const m = measure();
		if (!m) return;
		const r = els.current.stage!.getBoundingClientRect();
		const q = at ?? { x: r.left + r.width / 2, y: r.top + r.height / 2 };
		const p = { x: q.x - m.c.x, y: q.y - m.c.y };
		const v = live.current;
		set(zoomAt(v, v.s * f, p, p, m.size), anim);
	}, [measure, set]);

	useEffect(() => {
		if (!stage) return;
		const on = (e: WheelEvent) => {
			e.preventDefault();
			// Classified also while nothing zooms: a gesture begun while the
			// photo loads keeps its kind. By the event's own clock: a page
			// busy in the middle of a gesture is not a pause in it.
			const kind = classifyWheel(wheel.current, e, e.timeStamp);
			const m = measure();
			if (!m) return;
			const v = live.current;
			if (kind === 'zoom') {
				const p = { x: e.clientX - m.c.x, y: e.clientY - m.c.y };
				set(zoomAt(v, v.s * wheelFactor(e), p, p, m.size), false);
			} else if (v.s > 1) {
				const d = wheelPx(e);
				set(panBy(v, -d.x, -d.y, m.size), false);
			}
		};
		stage.addEventListener('wheel', on, { passive: false });
		return () => stage.removeEventListener('wheel', on);
	}, [stage, measure, set]);
	// A resized stage may leave the pan out of bounds.
	useEffect(() => {
		const on = () => { const m = measure(); if (m && live.current.s > 1) set(clampView(live.current, m.size), false); };
		addEventListener('resize', on);
		return () => removeEventListener('resize', on);
	}, [measure, set]);

	const handlers = useMemo(() => {
		// The pointers' positions and the view are measured afresh when a
		// finger is added or lifted: a pinch's last finger pans on.
		const rebase = () => { if (g.current) g.current.base = { pts: [...ptrs.current.values()].slice(0, 2), v: live.current }; };
		const cancel = (e: RPointerEvent) => {
			ptrs.current.delete(e.pointerId);
			if (!ptrs.current.size) g.current = null;
			else rebase();
		};
		const down = (e: RPointerEvent) => {
			// The main button only: another's menu may take its release.
			if (own(e.target) || e.button !== 0) return;
			// A first pointer starts afresh: a release missed (the mouse
			// let go outside the window) must not make this a pinch.
			if (e.isPrimary) { ptrs.current.clear(); g.current = null; }
			const p = { x: e.clientX, y: e.clientY };
			ptrs.current.set(e.pointerId, p);
			if (!g.current) {
				g.current = { start: p, single: true, fitted: live.current.s === 1, moved: false, onImg: !!els.current.img && e.target === els.current.img, base: { pts: [p], v: live.current } };
			} else {
				g.current.single = false;
				rebase();
			}
		};
		const move = (e: RPointerEvent) => {
			const x = g.current;
			if (!x || !ptrs.current.has(e.pointerId)) return;
			// A mouse let go where its release did not reach the stage.
			if (e.pointerType === 'mouse' && e.buttons === 0) { cancel(e); return; }
			const p = { x: e.clientX, y: e.clientY };
			ptrs.current.set(e.pointerId, p);
			if (!x.moved && dist(p, x.start) >= MOVE_PX) {
				x.moved = true;
				// Captured only once it drags, so a click keeps its target.
				try { els.current.stage?.setPointerCapture(e.pointerId); } catch { /* gone already */ }
			}
			const m = measure();
			if (!m) return;
			const pts = [...ptrs.current.values()].slice(0, 2);
			const b = x.base;
			if (pts.length >= 2 && b.pts.length >= 2) {
				const rel = (q: Point) => ({ x: q.x - m.c.x, y: q.y - m.c.y });
				const d0 = dist(b.pts[0]!, b.pts[1]!);
				const f = d0 > 0 ? dist(pts[0]!, pts[1]!) / d0 : 1;
				set(zoomAt(b.v, b.v.s * f, rel(mid(b.pts[0]!, b.pts[1]!)), rel(mid(pts[0]!, pts[1]!)), m.size), false);
			} else if (b.v.s > 1 && pts.length === 1 && b.pts.length === 1) {
				set(panBy(b.v, pts[0]!.x - b.pts[0]!.x, pts[0]!.y - b.pts[0]!.y, m.size), false);
			}
			if (live.current.s !== 1) x.fitted = false;
		};
		const up = (e: RPointerEvent): Release | null => {
			const x = g.current;
			if (!x || !ptrs.current.delete(e.pointerId)) return null;
			if (ptrs.current.size) { rebase(); return null; }
			g.current = null;
			const r: Release = { dx: e.clientX - x.start.x, dy: e.clientY - x.start.y, moved: x.moved, single: x.single, fitted: x.fitted && live.current.s === 1 };
			// A double click or tap on the photo toggles fitted and
			// DOUBLE_ZOOM about the point.
			if (r.single && !r.moved && x.onImg && els.current.img) {
				// When it was let go, not when a busy page got to it.
				const now = e.timeStamp, p = { x: e.clientX, y: e.clientY };
				const t = tap.current;
				if (t && now - t.t <= DOUBLE_TAP_MS && dist(t.p, p) <= DOUBLE_TAP_PX) {
					tap.current = null;
					const v = live.current;
					zoomBy((v.s > 1 ? MIN_ZOOM : DOUBLE_ZOOM) / v.s, v.s > 1 ? null : p, !reducedMotion());
				} else tap.current = { t: now, p };
			} else tap.current = null;
			return r;
		};
		const key = (e: KeyboardEvent) => {
			if (e.ctrlKey || e.metaKey || e.altKey || !els.current.img) return false;
			const anim = !reducedMotion();
			if (e.key === '+' || e.key === '=') zoomBy(ZOOM_STEP, null, anim);
			else if (e.key === '-') zoomBy(1 / ZOOM_STEP, null, anim);
			else if (e.key === '0') set(FITTED, anim);
			else if (e.shiftKey && live.current.s > 1 && e.key.startsWith('Arrow')) {
				const m = measure();
				if (!m) return false;
				const d = { ArrowLeft: [PAN_STEP, 0], ArrowRight: [-PAN_STEP, 0], ArrowUp: [0, PAN_STEP], ArrowDown: [0, -PAN_STEP] }[e.key];
				if (!d) return false;
				set(panBy(live.current, d[0]!, d[1]!, m.size), anim);
			} else return false;
			return true;
		};
		return { down, move, up, cancel, key };
	}, [measure, set, zoomBy]);

	const v = enabled ? view.v : FITTED;
	const anim = view.anim && !reducedMotion();
	const zoomed = v.s !== 1 || v.x !== 0 || v.y !== 0;
	return {
		enabled,
		fitted: v.s === 1,
		canZoomIn: enabled && v.s < MAX_ZOOM - EPS,
		canZoomOut: enabled && v.s > MIN_ZOOM + EPS,
		zoomIn: () => zoomBy(ZOOM_STEP, null, !reducedMotion()),
		zoomOut: () => zoomBy(1 / ZOOM_STEP, null, !reducedMotion()),
		reset: () => set(FITTED, !reducedMotion()),
		style: zoomed || anim ? { transform: zoomed ? `translate(${v.x}px, ${v.y}px) scale(${v.s})` : undefined, transition: anim ? 'transform .18s ease-out' : 'none' } : undefined,
		onPointerDown: handlers.down,
		onPointerMove: handlers.move,
		onPointerUp: handlers.up,
		onPointerCancel: handlers.cancel,
		onKey: handlers.key,
	};
}

// Ctrl+wheel (a trackpad's pinch) anywhere over a viewer never zooms the
// page; a plain wheel still scrolls what scrolls in it.
export function usePageZoomGuard(root: RefObject<HTMLElement | null>) {
	useEffect(() => {
		const b = root.current;
		if (!b) return;
		const on = (e: WheelEvent) => { if (e.ctrlKey) e.preventDefault(); };
		b.addEventListener('wheel', on, { passive: false });
		return () => b.removeEventListener('wheel', on);
	}, [root]);
}

// A click beside the photo, which closes a viewer: press and release on
// the element itself (not on the photo or a control in it), one pointer
// that moved less than MOVE_PX. The end of a drag or a pinch, also one
// that started beside, is not one. The close is done on click, the last
// event, so a touch's click cannot land on the page under the viewer.
// Touch pointers are captured by where they went down, so the release
// point is found by its position.
export function useBesideClick(close: () => void) {
	const closing = useRef(close);
	closing.current = close;
	return useMemo(() => {
		const ptrs = new Set<number>();
		let press: Point | null = null;
		let ok = false;
		return {
			onPointerDown: (e: RPointerEvent) => {
				if (e.isPrimary) ptrs.clear();
				ptrs.add(e.pointerId);
				ok = false;
				press = ptrs.size === 1 && e.target === e.currentTarget ? { x: e.clientX, y: e.clientY } : null;
			},
			onPointerUp: (e: RPointerEvent) => {
				ptrs.delete(e.pointerId);
				const p = press;
				press = null;
				const at = (typeof document.elementFromPoint === 'function' ? document.elementFromPoint(e.clientX, e.clientY) : null) ?? e.target;
				ok = !!p && dist(p, { x: e.clientX, y: e.clientY }) < MOVE_PX && at === e.currentTarget;
			},
			onPointerCancel: (e: RPointerEvent) => { ptrs.delete(e.pointerId); press = null; ok = false; },
			onClick: (e: RMouseEvent) => {
				const was = ok;
				ok = false;
				if (was && e.target === e.currentTarget) closing.current();
			},
		};
	}, []);
}
