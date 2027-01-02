/* Draws the emulated controller and lights up what is pressed. */
var Controller = (function () {
  'use strict';

  var BODY = 'M196 78C238 62 402 62 444 78C506 84 544 112 564 178C590 258 612 332 590 380' +
    'C571 418 522 412 492 370C466 334 440 310 398 306L242 306C200 310 174 334 148 370' +
    'C118 412 69 418 50 380C28 332 50 258 76 178C96 112 134 84 196 78Z';
  var OFFSET = { ls: [162, 158], pad: [244, 244], rs: [396, 244], face: [478, 158] };
  var SYMMETRIC = { ls: [244, 250], pad: [150, 162], rs: [396, 250], face: [490, 162] };

  /* faces are in the order south, east, west, north */
  var PADS = {
    series: { name: 'Xbox Series X|S', note: 'The best choice for most games and streaming apps.',
      at: OFFSET, body: ['#39414b', '#1a1f26'], grip: '#12161b', ink: '#e9eef4', faces: ['A', 'B', 'X', 'Y'],
      colors: ['#7ddb6a', '#ff6b5e', '#5fb0ff', '#ffd257'] },
    '360': { name: 'Xbox 360', note: 'For older apps that do not know newer controllers.',
      at: OFFSET, body: ['#f4f5f3', '#c3c8c9'], grip: '#8d9598', ink: '#2b3136', faces: ['A', 'B', 'X', 'Y'],
      colors: ['#3f9e2f', '#d6392c', '#2a77cf', '#d79a00'] },
    dualsense: { name: 'DualSense', note: 'Shows PlayStation 5 buttons in apps that support them.',
      at: SYMMETRIC, body: ['#fbfcff', '#cfd6e4'], grip: '#1b2130', trigger: '#9aa6bd', ink: '#5a6478', faces: ['cross', 'circle', 'square', 'triangle'],
      colors: ['#5a6478', '#5a6478', '#5a6478', '#5a6478'], touch: true },
    ds4: { name: 'DualShock 4', note: 'Shows PlayStation 4 buttons in apps that support them.',
      at: SYMMETRIC, body: ['#34435f', '#161e2e'], grip: '#0d1320', trigger: '#2a3853', ink: '#dbe4f5', faces: ['cross', 'circle', 'square', 'triangle'],
      colors: ['#8db4ff', '#ff8a80', '#f3a1d8', '#6fe0c0'], touch: true },
    'switch': { name: 'Switch Pro', note: 'Triggers become simple buttons, as on the real one.',
      at: OFFSET, body: ['#4a4c51', '#232529'], grip: '#17181b', ink: '#f1f1f1', faces: ['B', 'A', 'Y', 'X'],
      colors: ['#f1f1f1', '#f1f1f1', '#f1f1f1', '#f1f1f1'] }
  };
  var ORDER = ['series', '360', 'dualsense', 'ds4', 'switch'];

  function glyph(f, x, y, color) {
    var s = 'fill="none" stroke="' + color + '" stroke-width="4" stroke-linecap="round" stroke-linejoin="round"';
    if (f === 'cross') return '<path d="M' + (x - 8) + ' ' + (y - 8) + 'l16 16m0-16l-16 16" ' + s + '/>';
    if (f === 'circle') return '<circle cx="' + x + '" cy="' + y + '" r="9" ' + s + '/>';
    if (f === 'square') return '<path d="M' + (x - 8) + ' ' + (y - 8) + 'h16v16h-16z" ' + s + '/>';
    if (f === 'triangle') return '<path d="M' + x + ' ' + (y - 10) + 'l10 17h-20z" ' + s + '/>';
    return '<text x="' + x + '" y="' + (y + 9) + '" text-anchor="middle" font-size="26" font-weight="700" fill="' +
      color + '">' + f + '</text>';
  }

  function stick(id, p, at) {
    return '<g transform="translate(' + at + ')"><circle r="45" fill="#000" opacity=".28"/>' +
      '<g class="b stick" data-b="' + id + '"><circle r="34" fill="' + p.grip + '"/>' +
      '<circle r="25" fill="none" stroke="' + p.ink + '" stroke-opacity=".28" stroke-width="3"/></g></g>';
  }

  function svg(kind) {
    var p = PADS[kind], a = p.at, id = 'g' + kind, face = [[0, 34], [34, 0], [-34, 0], [0, -34]], out;
    out = '<svg viewBox="0 0 640 430" aria-hidden="true"><defs><linearGradient id="' + id + '" x1="0" y1="0" x2="0" y2="1">' +
      '<stop offset="0" stop-color="' + p.body[0] + '"/><stop offset="1" stop-color="' + p.body[1] + '"/></linearGradient></defs>' +
      '<path class="b" data-b="6" d="M122 74C124 34 150 16 188 16C208 16 214 30 214 52L212 80Z" fill="' + (p.trigger || p.grip) + '"/>' +
      '<path class="b" data-b="7" d="M518 74C516 34 490 16 452 16C432 16 426 30 426 52L428 80Z" fill="' + (p.trigger || p.grip) + '"/>' +
      '<path class="b" data-b="4" d="M104 106C120 72 160 58 252 58L250 92L110 124Z" fill="' + p.body[1] + '" stroke="#000" stroke-opacity=".3" stroke-width="2"/>' +
      '<path class="b" data-b="5" d="M536 106C520 72 480 58 388 58L390 92L530 124Z" fill="' + p.body[1] + '" stroke="#000" stroke-opacity=".3" stroke-width="2"/>' +
      '<path d="' + BODY + '" fill="url(#' + id + ')" stroke="#fff" stroke-opacity=".16" stroke-width="2.5"/>';
    if (p.touch)
      out += '<path class="b" data-b="17" d="M226 84H414L402 186Q400 196 388 196H252Q240 196 238 186Z" fill="' +
        (kind === 'dualsense' ? '#eef1f8' : '#1c2740') + '" stroke="#000" stroke-opacity=".22" stroke-width="2"/>';
    /* view/menu and guide */
    out += p.touch
      ? '<rect class="b" data-b="8" x="204" y="98" width="10" height="26" rx="5" fill="' + p.ink + '"/>' +
        '<rect class="b" data-b="9" x="426" y="98" width="10" height="26" rx="5" fill="' + p.ink + '"/>' +
        '<circle class="b" data-b="16" cx="320" cy="238" r="14" fill="' + p.ink + '"/>'
      : '<circle class="b" data-b="8" cx="272" cy="160" r="12" fill="' + p.ink + '" fill-opacity=".75"/>' +
        '<circle class="b" data-b="9" cx="368" cy="160" r="12" fill="' + p.ink + '" fill-opacity=".75"/>' +
        '<circle class="b" data-b="16" cx="320" cy="112" r="22" fill="' + p.ink + '"/>';
    out += stick(10, p, a.ls) + stick(11, p, a.rs);
    out += '<g transform="translate(' + a.pad + ')"><circle r="42" fill="#000" opacity=".16"/>' +
      '<path d="M-12-36h24v24h24v24h-24v24h-24v-24h-24v-24h24z" fill="' + p.grip + '" stroke="' + p.grip + '" stroke-width="5" stroke-linejoin="round"/>' +
      '<path class="b" data-b="12" d="M-12-36h24v22l-12 12l-12-12z" fill="' + p.grip + '"/>' +
      '<path class="b" data-b="13" d="M-12 36h24v-22l-12-12l-12 12z" fill="' + p.grip + '"/>' +
      '<path class="b" data-b="14" d="M-36-12v24h22l12-12l-12-12z" fill="' + p.grip + '"/>' +
      '<path class="b" data-b="15" d="M36-12v24h-22l-12-12l12-12z" fill="' + p.grip + '"/></g>';
    face.forEach(function (f, i) {
      var x = a.face[0] + f[0], y = a.face[1] + f[1];
      out += '<g><circle class="b" data-b="' + i + '" cx="' + x + '" cy="' + y + '" r="20" fill="' +
        (kind === 'dualsense' ? '#e3e8f2' : p.grip) + '"/>' + glyph(p.faces[i], x, y, p.colors[i]) + '</g>';
    });
    return out + '</svg>';
  }

  /* Show the state of a Gamepad API pad with the standard button layout; null releases all. */
  function update(root, pad) {
    var els = root.querySelectorAll('.b'), i, b, on, x, y;
    for (i = 0; i < els.length; i++) {
      b = +els[i].getAttribute('data-b');
      on = !!(pad && pad.buttons[b] && (pad.buttons[b].pressed || pad.buttons[b].value > 0.15));
      els[i].classList.toggle('on', on);
      if (b === 10 || b === 11) {
        x = pad ? pad.axes[b === 10 ? 0 : 2] || 0 : 0;
        y = pad ? pad.axes[b === 10 ? 1 : 3] || 0 : 0;
        els[i].setAttribute('transform', 'translate(' + (x * 13).toFixed(1) + ' ' + (y * 13).toFixed(1) + ')');
      }
    }
  }

  return { PADS: PADS, ORDER: ORDER, svg: svg, update: update };
})();
