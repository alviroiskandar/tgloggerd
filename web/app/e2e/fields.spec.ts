// SPDX-License-Identifier: GPL-2.0-or-later
// What a screen reader calls the password and token fields, as a browser
// works it out: the label alone, not the show button beside the input,
// with the hint as the description.
import { test, expect } from './fixtures.ts';

test('password and token fields are named by their label, not by the button that shows them', async ({ page, as }) => {
	await page.goto('/settings');
	const field = (name: string) => page.locator(`input[name="${name}"]`);
	await expect(field('current_password')).toHaveAccessibleName('Current password');
	await expect(field('new_password')).toHaveAccessibleName('New password');
	await expect(field('new_password')).toHaveAccessibleDescription('At least 8 characters.');
	await expect(field('confirm_password')).toHaveAccessibleName('Confirm new password');
	// The label's words still put the focus in the input.
	await page.getByText('Confirm new password', { exact: true }).click();
	await expect(field('confirm_password')).toBeFocused();

	await page.goto('/platform-fwd/bots');
	await page.click('button:has-text("Add bot")');
	await expect(field('bot-token')).toHaveAccessibleName('Token');
	await expect(field('bot-token')).toHaveAccessibleDescription(/never shown again/);

	await page.goto('/platform-fwd/telegram-discord');
	await page.click('button:has-text("Add webhook")');
	await expect(field('webhook-url')).toHaveAccessibleName('Discord webhook URL');

	await as('newpw');
	await page.goto('/');
	await expect(field('current_password')).toHaveAccessibleName('Temporary password');

	await as('public');
	await page.goto('/login');
	await expect(field('password')).toHaveAccessibleName('Password');
	await expect(page.getByRole('button', { name: 'Show password' })).toBeVisible();
	await page.goto('/password/set#token=standin-token');
	await expect(field('new_password')).toHaveAccessibleName('New password');
	await expect(field('confirm_password')).toHaveAccessibleName('New password again');
});
