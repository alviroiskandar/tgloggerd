// SPDX-License-Identifier: GPL-2.0-or-later
// Signing in and out through real redirects and cookies, and the pages
// email links lead to.
import { test, expect } from './fixtures.ts';

test('a signed-out visit goes to sign-in, then back to the page asked for; signing out ends there', async ({ page, as }) => {
	await as('public');
	await page.goto('/users');
	await expect(page).toHaveURL(/\/login\?next=%2Fusers$/);
	await page.fill('input[name=username]', 'gw_admin');
	await page.fill('input[name=password]', 'wrong');
	await page.click('button:has-text("Sign in")');
	await expect(page.getByRole('alert')).toHaveText('Wrong username or password.');
	await page.fill('input[name=password]', 'standin');
	await page.click('button:has-text("Sign in")');
	await expect(page).toHaveURL(/\/users$/);
	await expect(page.locator('.a-me-name')).toContainText('gw_admin');
	await page.click('button[aria-label="Sign out"]');
	await expect(page).toHaveURL(/\/login$/);
});

test('a set-password link takes the token out of the address bar and sets the password', async ({ page, as }) => {
	await as('public');
	await page.goto('/password/set#token=standin-token');
	await expect(page.getByRole('heading', { name: 'Choose a password' })).toBeVisible();
	await expect.poll(() => new URL(page.url()).hash).toBe('');
	await page.fill('input[name=new_password]', 'a long passphrase');
	await page.fill('input[name=confirm_password]', 'a long passphrase');
	await page.click('button:has-text("Set password")');
	await expect(page.getByRole('status')).toHaveText('Your password is set.');
	await page.click('a:has-text("Sign in")');
	await expect(page.getByRole('heading', { name: 'Sign in' })).toBeVisible();
});

test('an account without an email address is never asked for one', async ({ page, as }) => {
	await as('noemail');
	await page.goto('/users');
	await expect(page.getByRole('heading', { name: 'Users', level: 1 })).toBeVisible();
});

test('signing in with a temporary password asks for an own one first, on the page asked for', async ({ page, as }) => {
	await as('public');
	await page.goto('/groups');
	await page.fill('input[name=username]', 'mod_kernel');
	await page.fill('input[name=password]', 'standin');
	await page.click('button:has-text("Sign in")');
	await expect(page.getByRole('heading', { name: 'Choose your own password' })).toBeVisible();
	await expect(page).toHaveURL(/\/groups$/);
	await page.fill('input[name=current_password]', 'standin');
	await page.fill('input[name=new_password]', 'my own passphrase');
	await page.fill('input[name=confirm_password]', 'my own passphrase');
	await page.click('button:has-text("Set my password")');
	await expect(page.getByRole('heading', { name: 'Groups', level: 1 })).toBeVisible();
	await expect(page).toHaveURL(/\/groups$/);
	await page.reload();
	await expect(page.getByRole('heading', { name: 'Groups', level: 1 })).toBeVisible();
});

test('a password is shown and hidden while it is typed, and hidden again once it is sent', async ({ page, as }) => {
	await as('public');
	await page.goto('/login');
	const pw = page.locator('input[name=password]');
	const eye = page.getByRole('button', { name: 'Show password' });
	await page.fill('input[name=username]', 'gw_admin');
	await pw.pressSequentially('stadin');
	await expect(pw).toHaveAttribute('type', 'password');
	// The caret goes back to the typo; it and the focus stay through both
	// presses, so the typing goes on where it was.
	for (let i = 0; i < 4; i++) await pw.press('ArrowLeft');
	await eye.click();
	await expect(pw).toHaveAttribute('type', 'text');
	await expect(pw).toBeFocused();
	await page.keyboard.type('X');
	await expect(pw).toHaveValue('stXadin');
	await page.keyboard.press('Backspace');
	await eye.click();
	await expect(pw).toHaveAttribute('type', 'password');
	await expect(pw).toBeFocused();
	await page.keyboard.press('ArrowRight');
	await page.keyboard.type('n');
	await expect(pw).toHaveValue('standin');
	// By keyboard the button is the next stop, and keeps the focus.
	await page.keyboard.press('Tab');
	await expect(eye).toBeFocused();
	await page.keyboard.press('Space');
	await expect(pw).toHaveAttribute('type', 'text');
	await expect(eye).toBeFocused();
	// Refused: the page stays, with the password hidden again.
	await pw.fill('wrong');
	await pw.press('Enter');
	await expect(page.getByRole('alert')).toHaveText('Wrong username or password.');
	await expect(pw).toHaveAttribute('type', 'password');
	await pw.fill('standin');
	await eye.click();
	await pw.press('Enter');
	await expect(page.locator('.a-me-name')).toContainText('gw_admin');
});

test('the button lies inside its field on a phone, and leaves the text its room', async ({ page }) => {
	await page.setViewportSize({ width: 390, height: 800 });
	await page.goto('/settings');
	for (const name of ['current_password', 'new_password', 'confirm_password']) {
		const field = page.locator(`input[name=${name}]`);
		const eye = page.locator('.a-password', { has: field }).getByRole('button');
		await eye.scrollIntoViewIfNeeded();
		const f = (await field.boundingBox())!;
		const b = (await eye.boundingBox())!;
		expect(b.y).toBeGreaterThanOrEqual(f.y);
		expect(b.y + b.height).toBeLessThanOrEqual(f.y + f.height);
		expect(b.x + b.width).toBeLessThanOrEqual(f.x + f.width);
		const pad = await field.evaluate((e) => parseFloat(getComputedStyle(e).paddingRight));
		expect(f.x + f.width - pad).toBeLessThanOrEqual(b.x);
	}
	expect(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth)).toBe(true);
});

test('the box to stay signed in is ticked by choice, outlives a refused try, and starts empty on the next visit', async ({ page, as }) => {
	// Sign in, and return what the browser asked the server for.
	const signIn = async (password: string) => {
		await page.fill('input[name=username]', 'gw_admin');
		await page.fill('input[name=password]', password);
		const sent = page.waitForRequest((r) => r.method() === 'POST' && r.url().endsWith('/api/login'));
		await page.click('button:has-text("Sign in")');
		return ((await sent).postDataJSON() as { remember?: boolean }).remember;
	};
	await as('public');
	await page.goto('/login');
	const box = page.getByRole('checkbox', { name: 'Keep me signed in for 30 days' });
	await expect(box).not.toBeChecked();
	// By keyboard it comes after the password; a click on its words ticks it too.
	await page.getByRole('button', { name: 'Show password' }).focus();
	await page.keyboard.press('Tab');
	await expect(box).toBeFocused();
	await page.getByText('Keep me signed in for 30 days').click();
	await expect(box).toBeChecked();
	expect(await signIn('wrong')).toBe(true);
	await expect(page.getByRole('alert')).toHaveText('Wrong username or password.');
	await expect(box).toBeChecked();
	expect(await signIn('standin')).toBe(true);
	await expect(page.locator('.a-me-name')).toContainText('gw_admin');

	await page.click('button[aria-label="Sign out"]');
	await expect(page).toHaveURL(/\/login$/);
	await expect(box).not.toBeChecked();
	expect(await signIn('standin')).toBe(false);
	await expect(page.locator('.a-me-name')).toContainText('gw_admin');
});
