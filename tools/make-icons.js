// Render app/icon.png and app/largeIcon.png from the controller drawing. Needs playwright.
const fs = require('fs'), path = require('path');
const { chromium } = require('playwright');
const app = path.join(__dirname, '..', 'app');
const drawing = new Function(fs.readFileSync(path.join(app, 'controller.js'), 'utf8') + ';return Controller')().svg('series');
(async () => {
  const browser = await chromium.launch();
  for (const [name, size] of [['icon', 80], ['largeIcon', 130]]) {
    const page = await browser.newPage({ viewport: { width: size, height: size } });
    await page.setContent(`<body style="margin:0;background:radial-gradient(circle at 50% 35%,#7be08a,#2f9c55);height:100vh;
      display:grid;place-items:center;font-family:sans-serif"><div style="width:${size * 0.86}px;line-height:0">${drawing}</div>`);
    await page.screenshot({ path: path.join(app, name + '.png') });
  }
  await browser.close();
})();
