// Drives the settings app in Chromium with remote-control keys. Commands the app sends run for
// real in a temporary directory, with the real 8bitdo-start and a native build of the driver.
const fs = require('fs'), os = require('os'), path = require('path');
const { spawnSync } = require('child_process');
const { chromium } = require('playwright');

const repo = path.join(__dirname, '..');
const shots = path.join(repo, 'build', 'shots');
const EXTRA = '/tmp/8bitdo-driver.extra';
const VERSION = /VERSION = "(.*)"/.exec(fs.readFileSync(path.join(repo, 'build/app/version.js'), 'utf8'))[1];
let failed = 0;
const check = (ok, what) => { console.log((ok ? 'ok    ' : 'FAIL  ') + what); if (!ok) failed++; };

(async () => {
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'app-test-')), dir = path.join(tmp, 'var/lib/webosbrew/8bitdo');
  const tv = { commands: [], state: 'xinput', version: null, reply: null, pads: [] };
  fs.mkdirSync(dir, { recursive: true });
  fs.mkdirSync(shots, { recursive: true });
  fs.rmSync(EXTRA, { force: true });
  const setUp = () => {
    fs.copyFileSync(path.join(repo, '8bitdo-start'), path.join(dir, '8bitdo-start'));
    // "run" would need a TV
    fs.writeFileSync(path.join(dir, '8bitdo-driver'),
      `#!/bin/sh\n[ "$1" = run ] && exit 0\nexec ${repo}/build/native/8bitdo-driver "$@"\n`, { mode: 0o755 });
    fs.writeFileSync(path.join(dir, 'options'), '');
  };
  const options = () => fs.readFileSync(path.join(dir, 'options'), 'utf8').trim();

  const browser = await chromium.launch();
  const page = await browser.newPage({ viewport: { width: 1920, height: 1080 } });
  page.on('pageerror', e => check(false, 'page error: ' + e.message));
  await page.exposeFunction('tvExec', command => {
    tv.commands.push(command);
    if (tv.reply) return tv.reply;
    const poll = /8bitdo-start test (\w+);/.exec(command);
    if (poll) {                                 // waits for a change, like the driver
      const pads = () => JSON.stringify(tv.pads), hash = s => String(s.split('').reduce((h, c) => (h * 31 + c.charCodeAt(0)) >>> 0, 7));
      return new Promise(resolve => {
        const end = Date.now() + 1000;
        (function look() {
          if (hash(pads()) === poll[1] && Date.now() < end) return setTimeout(look, 10);
          resolve({ returnValue: true, stdoutString: `{"key":"${hash(pads())}","pads":${pads()}}` });
        })();
      });
    }
    if (/8bitdo-start rumble/.test(command)) return { returnValue: true, stdoutString: '' };
    if (/listApps/.test(command)) return { returnValue: true, stdoutString: JSON.stringify({ returnValue: true, apps: [
      { id: 'com.example.tv', title: 'Zebra TV' }, { id: 'com.example.game', title: 'Arcade' }, { id: 'hidden', title: 'Hidden', visible: false }] }) };
    if (/\/install\.sh/.test(command)) { setUp(); return { returnValue: true, stdoutString: 'Installed' }; }
    if (/\/uninstall\.sh/.test(command)) { fs.rmSync(dir, { recursive: true }); fs.mkdirSync(dir); return { returnValue: true, stdoutString: '' }; }
    const r = spawnSync('sh', ['-c', command.split('/var/lib/webosbrew/8bitdo').join(dir)], { encoding: 'utf8' });
    if (r.status) return { returnValue: false, errorText: 'exit ' + r.status, stdoutString: r.stdout, stderrString: r.stderr };
    if (/8bitdo-start quiet/.test(command)) tv.quiet = true;
    if (/8bitdo-start (status|quiet)/.test(command) && /"driver"/.test(r.stdout)) {
      const s = JSON.parse(r.stdout);           // throws if the real output is not JSON
      Object.assign(s.driver, { running: true, adapters: [{ port: '1-1', id: '2dc8:310a', product: 'x', state: tv.state }].concat(tv.second || []) });
      if (tv.version) s.driver.version = tv.version;
      r.stdout = JSON.stringify(s);
    }
    return { returnValue: true, stdoutString: r.stdout };
  });
  await page.addInitScript(() => {
    window.PalmServiceBridge = function () {};
    window.PalmServiceBridge.prototype.call = function (uri, args) {
      if (uri !== 'luna://org.webosbrew.hbchannel.service/exec') throw new Error(uri);
      window.tvExec(JSON.parse(args).command).then(r => this.onservicecallback(JSON.stringify(r)));
    };
    window.pad = null;
    window.close = () => { window.left = true; };
    navigator.getGamepads = () => [window.stalePad, window.pad];
  });
  const key = async (...names) => { for (const n of names) await page.keyboard.press(n); };
  const text = s => page.locator(s).innerText();
  const waitText = (s, t) => page.locator(s, { hasText: t }).first().waitFor({ timeout: 8000 }).then(() => true, () => false);
  const waitOptions = async re => { for (let i = 0; i < 50; i++) { if (re.test(options())) return true; await page.waitForTimeout(100); } console.log('      options: ' + options()); return false; };
  const shot = name => page.waitForTimeout(250).then(() => page.screenshot({ path: path.join(shots, name + '.png') }));
  const focused = () => page.evaluate(() => { const e = document.querySelector('#dialog:not([hidden]) .focus') || document.querySelector('.focus'); return e.innerText; });
  const row = async label => { for (let i = 0; i < 16; i++) await key('ArrowUp'); for (let i = 0; i < 16 && !(await focused()).startsWith(label); i++) await key('ArrowDown'); };

  await page.goto('file://' + path.join(repo, 'build/app/index.html'));
  check(await waitText('.setup h2', 'Install the driver'), 'offers to install the driver');
  await shot('install');
  await key('Enter');
  check(await waitText('.row b', 'Guide button'), 'shows the settings after installing');
  check(tv.commands.some(c => c.includes(`'${repo}/build/app/driver'/install.sh`)), 'installs the driver from the app\'s own folder');
  check((await text('#status')) === 'Controller connected', 'shows the connection');

  await key('ArrowRight', 'ArrowRight');
  check(await waitOptions(/^--pad dualsense$/), 'saves the controller type once');
  check(tv.commands.filter(c => / set /.test(c)).length === 1, 'waits for quick changes to settle');
  await shot('dualsense');
  for (const [n, k] of [['ds4', 'ArrowRight'], ['switch', 'ArrowRight'], ['360', 'ArrowLeft'], ['series', 'ArrowLeft']]) {
    if (n === '360') await key('ArrowLeft', 'ArrowLeft');
    await key(k); await shot(n);
  }
  check(await waitOptions(/^--pad series$/), 'back to Xbox Series');

  await row('Guide button, short'); await key('Enter');
  check((await focused()) === 'TV default', 'Guide: shows the current choice');
  await shot('guide');
  await key('ArrowRight', 'Enter');
  check(await waitOptions(/^--pad series --guide home$/) && /TV Home/.test(await focused()), 'Guide, short press: TV Home');
  await key('Enter', 'ArrowRight', 'Enter');
  await waitText('.item', 'Arcade');
  check((await page.locator('.item').allInnerTexts()).join() === 'Arcade,Zebra TV', 'lists the apps in order, without hidden ones');
  await key('Escape');
  check((await focused()) === 'TV Home', 'Back returns to the actions');
  await key('ArrowRight', 'Enter');
  await waitText('.item', 'Arcade');
  await key('ArrowDown', 'Enter');
  check(await waitOptions(/--guide app:com\.example\.tv$/) && /Zebra TV/.test(await focused()), 'Guide, short press: open an app');
  await key('ArrowDown', 'Enter');
  check((await focused()) === 'Send to app', 'Guide: long press has its own choice');
  await key('ArrowDown', 'ArrowRight', 'Enter');
  check(await waitOptions(/--guide app:com\.example\.tv --guide-hold button:b$/), 'Guide, long press: act as B');
  await shot('guide-set');

  await row('Swap'); await key('ArrowRight');
  await row('Rumble'); await key('ArrowLeft', 'ArrowLeft');
  await row('Stick'); await key('ArrowRight', 'ArrowRight');
  check(await waitOptions(/--swap-ab --deadzone 10 --rumble 50/), 'swap, dead zone and rumble');

  // the controller test, first with what the driver reports, then with the browser's own gamepad
  const none = () => ({ rumble: true, buttons: Array(17).fill(0), axes: [0, 0, 0, 0] });
  const press = async (b, axes) => { const p = none(); b.forEach(i => { p.buttons[i] = 100; }); if (axes) p.axes = axes; tv.pads = [p]; await page.waitForTimeout(350); };
  await row('Test'); await key('Enter');
  check(await waitText('.hint', 'No controller found'), 'test: says when no controller is there');
  tv.pads = [none()];
  check(await waitText('.hint', '0 of 17'), 'test: finds the controller');
  check(/hold B .* 3 seconds/.test(await text('.leave')), 'test: tells how to close it');
  await press([0, 12], [100, -50, 0, 0]);
  check(await page.evaluate(() => document.querySelectorAll('.chip.on').length === 2 && document.querySelector('.test-art [data-b="0"]').classList.contains('on')) &&
    (await text('.stick-test:first-child span')) === '100, -50', 'test: shows buttons and sticks');
  await shot('test');
  await page.keyboard.press('Escape'); await page.waitForTimeout(600);
  check(await page.locator('.box.test').isVisible(), 'test: a key sent by the controller does not leave the test');
  await press([]);
  check((await text('.hint')).startsWith('2 of 17') && await page.locator('.chip.seen').count() === 2, 'test: remembers what was tested');
  await press([6]);
  check(tv.commands.filter(c => /rumble 100 0;/.test(c)).length === 2, 'test: A and LT rumble');
  await press([]); await page.waitForTimeout(900);
  await key('ArrowRight'); await page.waitForTimeout(500);
  await key('Enter'); await page.waitForTimeout(600);
  check(tv.commands.some(c => /rumble 0 100;/.test(c)), 'test: the remote works the rumble buttons');
  await key('Escape'); await page.waitForTimeout(600);
  check(!(await page.locator('#dialog').isVisible()), 'test: Back on the remote leaves');
  await key('Enter'); await waitText('.hint', '0 of 17');
  await page.evaluate(() => { const b = Array.from({ length: 17 }, () => ({ pressed: false, value: 0 })); b[1] = { pressed: true, value: 1 };
    window.pad = { mapping: 'standard', buttons: b, axes: [0, 0, 0, 0] }; });
  await page.waitForTimeout(500);
  check(await page.locator('.chip.on').count() === 1, 'test: works with the browser\'s gamepad');
  await page.waitForTimeout(1000);
  check(/Keep holding to close: 2/.test(await text('.leave')), 'test: counts down while B is held');
  await shot('test-leave');
  await page.waitForTimeout(1700);
  check(!(await page.locator('#dialog').isVisible()), 'test: holding B leaves');
  await page.keyboard.press('Escape');         // the TV's version of the same B, still held
  await page.waitForTimeout(100);
  check(await page.evaluate(() => !window.left), 'test: leaving with B does not leave the app');
  await page.evaluate(() => { window.pad = null; }); await page.waitForTimeout(1200);

  // the menu reads the controller itself, and does not count a press twice
  const tap = async (b, key) => {
    await page.evaluate(i => { const b = Array.from({ length: 17 }, () => ({ pressed: false, value: 0 })); b[i] = { pressed: true, value: 1 };
      window.pad = { mapping: 'standard', buttons: b, axes: [0, 0, 0, 0] }; }, b);
    await page.waitForTimeout(60);
    if (key) await page.keyboard.press(key);
    await page.evaluate(() => { window.pad = { mapping: 'standard', buttons: Array.from({ length: 17 }, () => ({ pressed: false, value: 0 })), axes: [0, 0, 0, 0] }; });
    await page.waitForTimeout(60);
  };
  await row('Rumble'); await page.waitForTimeout(400);
  await tap(13);
  check((await focused()).startsWith('Stick'), 'menu: the controller works without keys from the TV');
  await tap(13, 'ArrowDown');
  check((await focused()).startsWith('Test'), 'menu: the same press from the TV is not counted twice');
  await page.waitForTimeout(400);
  await tap(13); await tap(0);
  check(await waitText('.box h2', 'Button layout'), 'menu: A opens');
  await tap(1);
  check(!(await page.locator('#dialog').isVisible()), 'menu: B goes back');
  await page.evaluate(() => { const pad = (i, t) => { const b = Array.from({ length: 17 }, () => ({ pressed: false, value: 0 }));
    if (i >= 0) b[i] = { pressed: true, value: 1 }; return { mapping: 'standard', connected: true, timestamp: t, buttons: b, axes: [0, 0, 0, 0] }; };
    window.stalePad = pad(13, 1); window.pad = pad(-1, 2); });
  { const before = await focused(); await page.waitForTimeout(900);
    check(await focused() === before, 'menu: a replaced controller with a stuck button is ignored'); }
  await page.evaluate(() => { window.stalePad = null; });
  await page.evaluate(() => { window.pad = null; }); await page.waitForTimeout(400);


  await row('Button layout'); await key('Enter');
  check(/^A\s+B$/.test(await focused()), 'the layout shows swapped buttons');
  await shot('layout');
  const cut = await page.evaluate(() => { const l = document.querySelector('.list'); return l.scrollHeight - l.clientHeight; });
  check(cut <= 0, 'the whole layout fits on the screen');
  await key('Enter'); await shot('assign');
  check((await focused()) === 'Standard', 'an unchanged button is standard');
  await key('ArrowUp', 'ArrowUp', 'ArrowUp', 'ArrowUp', 'ArrowRight', 'Enter');  // Y
  check(await waitOptions(/--map a:y/), 'A acts as Y');
  check(/^A\s+Y$/.test(await focused()), 'and the layout shows it');
  await key('ArrowDown', 'ArrowDown', 'ArrowDown', 'ArrowDown');
  check((await focused()).startsWith('L4'), 'L4 is in the layout');
  await key('Enter');
  check(await waitText('.box h2', 'Press L4 now'), 'asks to press L4');
  await page.waitForTimeout(900); await shot('learn');
  fs.writeFileSync(EXTRA, 'x14.0 1\n');
  check(await waitText('.box h2', 'L4 acts as'), 'recognises the press');
  await key('ArrowUp', 'ArrowUp', 'ArrowUp', 'ArrowUp', 'Enter');
  check(await waitOptions(/--map a:y --map x14\.0:(a|x)$/), 'L4 is assigned');
  await page.waitForTimeout(300); await shot('layout-changed');
  await page.keyboard.press('Escape');
  await page.reload();
  await waitText('.row b', 'Guide button');
  await row('Button layout'); await key('Enter');
  check((await page.locator('.item.changed').allInnerTexts()).some(t => t.startsWith('L4')), 'remembers L4 after a restart');
  await page.locator('.item', { hasText: 'Reset all' }).click();
  await page.keyboard.press('Escape');
  check(await waitOptions(/^(?!.*--map)/), 'reset, with the pointer');

  fs.writeFileSync(path.join(dir, 'options'), '--id 1234:abcd --no-rumble --x360 --map guide:none\n');
  check(await waitText('#pad-name', 'Xbox 360'), 'picks up changes made elsewhere');
  await row('Swap'); await key('ArrowRight');
  check(await waitOptions(/^--pad 360 --guide off --guide-hold off --swap-ab --rumble 0 --id 1234:abcd$/), 'keeps options it has no control for');

  await page.evaluate(() => { const b = Array.from({ length: 17 }, () => ({ pressed: false, value: 0 }));
    b[0] = { pressed: true, value: 1 }; window.pad = { mapping: 'standard', buttons: b, axes: [1, 0, 0, 0] }; });
  await page.waitForTimeout(150);
  check(await page.evaluate(() => document.querySelector('#art [data-b="0"]').classList.contains('on') &&
    /translate\(13/.test(document.querySelector('#art [data-b="10"]').getAttribute('transform'))), 'shows live input');
  await shot('live');
  await page.evaluate(() => { window.pad = null; });

  await page.mouse.move(5, 5);         // away from the lists
  await page.waitForTimeout(500);      // what the controller just did is not done again for a key
  await row('Controller turns the TV on'); await key('ArrowRight', 'ArrowDown', 'ArrowRight');
  check(await waitOptions(/--power-on --power-off/), 'the TV follows the controller');
  await shot('power');
  await key('ArrowUp', 'ArrowRight');
  check(await waitOptions(/--usb-wake --power-off/), 'also from deep sleep');
  await shot('power');
  await key('ArrowDown', 'ArrowDown', 'ArrowLeft');
  check(await waitOptions(/--power-off --no-home-remote/), 'a controller on Home, too');
  await shot('home-remote');
  await row('Remote control in apps'); await key('Enter');
  check(await waitText('.item', 'All other apps'), 'lists the apps for the remote');
  await key('ArrowRight', 'Enter');
  check(await waitOptions(/--remote-app com\.example\.game /) && /Arcade\s+Remote/.test(await focused()), 'an app gets the remote');
  await shot('remote-apps');
  await key('Enter');
  check(await waitOptions(/--pad-app com\.example\.game /), 'or stays a controller');
  await key('ArrowLeft', 'Enter');
  check(await waitOptions(/--remote-all --pad-app /), 'all others get the remote');
  await key('Enter');
  check(await waitOptions(/--no-remote-auto --pad-app /), 'or none');
  await key('Enter', 'ArrowRight', 'Enter', 'Escape');
  check(await waitText('.focus em', 'Automatic'), 'and back to automatic');
  await row('Remote control on Home');
  await key('ArrowRight', 'ArrowUp', 'ArrowUp', 'ArrowLeft', 'ArrowLeft', 'ArrowDown', 'ArrowLeft');
  check(await waitOptions(/--rumble 0 --id 1234:abcd$/), 'or not');
  await row('Button layout'); await key('Enter', 'Enter');
  await key('ArrowDown', 'ArrowLeft', 'ArrowLeft');
  check((await focused()) === 'TV volume up', 'TV volume is in the list');
  await key('Enter');
  check(await waitOptions(/--map a:volup/), 'a button changes the volume');
  await key('Enter'); await shot('assign-tv');
  await key('ArrowUp', 'ArrowRight', 'ArrowRight', 'Enter');
  await page.keyboard.press('Escape');
  // closing it, with a change that is not saved yet
  await page.evaluate(() => { window.left = false; window.PalmSystem = { platformBack() { window.asked = true; } }; });
  await row('Swap'); await key('Escape');
  check(await waitText('.box h2', 'Close the app?'), 'B on the main screen asks'); await shot('close');
  await key('ArrowRight', 'Enter');
  check(await page.evaluate(() => !window.left && document.getElementById('dialog').hidden), 'and can be called back');
  await key('ArrowRight', 'Escape', 'Enter');
  check(await page.waitForFunction(() => window.left, null, { timeout: 8000 }).then(() => true, () => false), 'or closes the app');
  check(/--swap-ab/.test(options()) && await page.evaluate(() => !window.asked), 'after saving, and without the TV\'s own popup');
  // going Home with a change that is not saved yet
  const hide = h => page.evaluate(v => { Object.defineProperty(document, 'hidden', { configurable: true, get: () => v });
    document.dispatchEvent(new Event('visibilitychange')); }, h);
  await row('Swap'); await key('ArrowLeft');
  await page.evaluate(() => { window.left = false; });
  await hide(true);
  check(await page.waitForFunction(() => window.left, null, { timeout: 8000 }).then(() => true, () => false), 'closes when another app takes over');
  check(!/--swap-ab/.test(options()), 'after saving the last change');
  await hide(false);
  await key('ArrowRight');
  check(await waitOptions(/--swap-ab/), 'and still works if it stays open');

  await row('Controller mode');
  check(/X-input/.test(await focused()), 'shows the controller\u2019s mode');
  await key('Enter'); await shot('mode'); await key('Enter');
  check(await waitText('.box h2', '1. Turn the controller off') && tv.quiet !== undefined, 'leads to D-input mode: off');
  await page.waitForTimeout(1500); await shot('mode-off');
  check(await page.locator('.box h2', { hasText: '1. Turn' }).isVisible(), 'waits for the controller');
  tv.state = 'idle';
  check(await waitText('.box h2', '2. Hold B'), 'then on');
  await shot('mode-on');
  await page.keyboard.press('Escape');
  check(await page.locator('.box h2', { hasText: '2. Hold B' }).isVisible(), 'the held B does not cancel');
  tv.state = 'connecting';
  check(await waitText('.row em', 'Connecting'), 'a controller that is being connected is not off');
  tv.state = 'xinput';
  check(await waitText('.box h2', 'started in X-input'), 'tells when it did not work');
  await shot('mode-wrong'); await key('Enter');
  tv.second = [{ port: '4-1', id: '2dc8:310b', product: 'y', state: 'xinput' }];       // somebody else's
  await key('Enter'); await row('Controller mode'); await page.waitForTimeout(4500);
  await key('Enter', 'Enter');
  await waitText('.box h2', '1. Turn'); await page.waitForTimeout(1500); tv.state = 'idle';
  await waitText('.box h2', '2. Hold B'); tv.state = 'dinput';
  check(await waitText('.box h2', 'Done: D-input'), 'and when it did, with a second controller');
  tv.second = null;
  await key('Enter');
  check(await waitText('.focus em', 'D-input'), 'shows the new mode');
  await row('Turn the controller off'); await key('Enter');
  await page.waitForTimeout(1500); await shot('off');
  tv.state = 'idle';
  check(await waitText('#toast', 'The controller is off') && !(await page.locator('#dialog').isVisible()), 'explains how to turn it off');
  tv.state = 'dinput'; await page.waitForTimeout(4500);
  await row('Diagnostics'); await key('Enter');
  check(await waitText('.log', 'Log:'), 'diagnostics');
  await key('Enter');
  tv.state = 'idle';
  check(await waitText('#status', 'Turn the controller on'), 'notices that the controller is off');

  await row('Remove'); await key('Enter'); await shot('remove');
  check((await focused()) === 'Keep it', 'removing asks first, with the safe answer focused');
  await key('ArrowRight', 'Enter');
  check(await waitText('.setup h2', 'Install the driver'), 'removes the driver');

  setUp(); tv.version = '1.3.9';
  await page.reload();
  check(await waitText('.setup h2', 'Update the driver'), 'offers to update an older driver (bundled ' + VERSION + ')');
  fs.writeFileSync(path.join(dir, '8bitdo-start'), 'case "$1" in\nstart) ;;\nesac\n');
  await page.reload();
  check(await waitText('.setup h2', 'Update the driver'), 'also a driver from before the app');
  tv.reply = { returnValue: false, errorText: 'Denied method call "exec" for category "/"' };
  await page.reload();
  check(await waitText('.setup h2', 'Homebrew Channel refused'), 'explains denied access');
  tv.reply = { returnValue: false, errorText: 'Service does not exist: org.webosbrew.hbchannel.service.' };
  await page.reload();
  check(await waitText('.setup h2', 'Homebrew Channel is not available'), 'explains a missing Homebrew Channel');

  await browser.close();
  fs.rmSync(tmp, { recursive: true });
  fs.rmSync(EXTRA, { force: true });
  console.log(failed ? 'APP FAILED' : 'APP PASSED');
  process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); process.exit(1); });
