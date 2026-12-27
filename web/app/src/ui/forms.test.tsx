// SPDX-License-Identifier: GPL-2.0-or-later
// @vitest-environment happy-dom
import { afterEach, describe, expect, it, vi } from 'vitest';
import { useState } from 'react';
import { cleanup, createEvent, fireEvent, render, screen } from '@testing-library/react';
import { ChatPicker, Field, MultiPicker, PasswordInput, SecretInput } from './forms.tsx';

afterEach(() => { cleanup(); vi.unstubAllGlobals(); });

describe('pickers inside a field label', () => {
	it('name the chat picker\'s button after its state, not the label\'s whole text', () => {
		vi.stubGlobal('fetch', async () => new Response('{"items":[],"next_cursor":null}', { headers: { 'content-type': 'application/json' } }));
		const { rerender } = render(<Field label="Telegram chat" hint="A long hint about chats."><ChatPicker value={null} onChange={() => {}} search={{ kind: 'group' }} /></Field>);
		expect(screen.getByRole('button', { name: 'Choose a chat' })).toBeTruthy();
		rerender(<Field label="Telegram chat" hint="A long hint about chats."><ChatPicker value={{ id: -1, title: 'Rust', kind: 'group' }} onChange={() => {}} search={{ kind: 'group' }} /></Field>);
		expect(screen.getByRole('button', { name: 'Chat: Rust. Change' })).toBeTruthy();
	});

	it('name the multi-picker\'s input after what it adds, not after its chips', () => {
		render(<Field label="Groups" hint="Hint."><MultiPicker value={[{ id: -1, title: 'Rust', kind: 'group' }]} onChange={() => {}} options={[]} placeholder="Add a group..." /></Field>);
		expect(screen.getByRole('textbox', { name: 'Add a group...' })).toBeTruthy();
	});
});

describe('a password field', () => {
	const input = () => document.querySelector<HTMLInputElement>('input')!;
	const toggle = () => screen.getByRole('button', { name: 'Show new password' });

	it('is hidden at first, and its button shows and hides the same input without losing the text', () => {
		render(<PasswordInput what="new password" name="new_password" autoComplete="new-password" minLength={8} required />);
		const el = input();
		expect(el.type).toBe('password');
		expect(toggle().getAttribute('aria-pressed')).toBe('false');
		expect(toggle().title).toBe('Show new password');
		fireEvent.change(el, { target: { value: 'a long passphrase' } });
		fireEvent.click(toggle());
		expect(input()).toBe(el);
		expect([el.type, el.value]).toEqual(['text', 'a long passphrase']);
		// The name stays; aria-pressed tells the state.
		expect(toggle().getAttribute('aria-pressed')).toBe('true');
		expect(toggle().title).toBe('Hide new password');
		fireEvent.click(toggle());
		expect([el.type, el.value]).toEqual(['password', 'a long passphrase']);
	});

	it('passes the input\'s attributes on, and keeps browsers from correcting the text', () => {
		render(<PasswordInput name="new_password" autoComplete="new-password" minLength={8} required />);
		expect(input().name).toBe('new_password');
		expect(input().getAttribute('autocomplete')).toBe('new-password');
		expect(input().minLength).toBe(8);
		expect(input().required).toBe(true);
		expect(input().getAttribute('spellcheck')).toBe('false');
		expect(input().getAttribute('autocapitalize')).toBe('off');
		expect(input().getAttribute('autocorrect')).toBe('off');
	});

	it('works as a controlled field', () => {
		function Controlled() {
			const [v, setV] = useState('');
			return <><PasswordInput what="new password" value={v} onChange={(e) => setV(e.target.value)} /><output>{v}</output></>;
		}
		render(<Controlled />);
		fireEvent.click(toggle());
		fireEvent.change(input(), { target: { value: 'typed in sight' } });
		expect(screen.getByRole('status').textContent).toBe('typed in sight');
		fireEvent.click(toggle());
		expect([input().type, input().value]).toEqual(['password', 'typed in sight']);
	});

	it('does not submit its form with the button, and leaves the focus in the input when it is pressed', () => {
		const submit = vi.fn((e: React.FormEvent) => e.preventDefault());
		render(<form onSubmit={submit}><PasswordInput what="new password" /></form>);
		fireEvent.click(toggle());
		expect(submit).not.toHaveBeenCalled();
		const down = createEvent.mouseDown(toggle());
		fireEvent(toggle(), down);
		expect(down.defaultPrevented).toBe(true);
	});

	it('hides the password again when its form is submitted', () => {
		render(<form onSubmit={(e) => e.preventDefault()}><PasswordInput what="new password" /></form>);
		fireEvent.click(toggle());
		expect(input().type).toBe('text');
		fireEvent.submit(document.querySelector('form')!);
		expect(input().type).toBe('password');
		expect(toggle().getAttribute('aria-pressed')).toBe('false');
	});

});

describe('a field whose input has a button beside it', () => {
	it('is named by its label alone and described by its hint', () => {
		render(
			<>
				<Field label="New password" hint="At least 8 characters."><PasswordInput what="new password" /></Field>
				<Field label="Token" hint="Saved write-only."><SecretInput id="bot-token" value="" onChange={() => {}} what="token" /></Field>
			</>,
		);
		// A password input has no role to find it by until it is shown.
		const pw = document.querySelector('input')!;
		fireEvent.click(screen.getByRole('button', { name: 'Show new password' }));
		expect(screen.getByRole('textbox', { name: 'New password', description: 'At least 8 characters.' })).toBe(pw);
		expect(screen.getByRole('textbox', { name: 'Token', description: 'Saved write-only.' }).id).toBe('bot-token');
		// A click on the label still goes to the input.
		expect(pw.closest('label')!.control).toBe(pw);
	});

	it('points to no hint when there is none', () => {
		render(<Field label="Password"><PasswordInput /></Field>);
		expect(document.querySelector('input')!.hasAttribute('aria-describedby')).toBe(false);
	});
});
