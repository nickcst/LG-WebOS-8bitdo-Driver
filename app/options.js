/* Translate between the driver's command-line options and the app's settings. */
var Options = (function () {
  'use strict';

  function defaults() {
    return { pad: 'series', guide: 'pass', guideHold: 'pass', swap: false, deadzone: 0, rumble: 100, powerOn: false, powerOff: false, homeRemote: true, remoteOther: 'auto', apps: {}, maps: [], other: [] };
  }

  /* Options this app has no control for (--id, --all, ...) are kept as they are. */
  function parse(text) {
    var s = defaults(), w = (text || '').split(/\s+/).filter(Boolean), i, m;
    for (i = 0; i < w.length; i++) {
      switch (w[i]) {
      case '--pad': s.pad = w[++i]; break;
      case '--x360': s.pad = '360'; break;
      case '--guide': s.guide = w[++i]; break;
      case '--guide-hold': s.guideHold = w[++i]; break;
      case '--home-button': s.guide = 'home'; break;
      case '--swap-ab': s.swap = true; break;
      case '--power-on': s.powerOn = s.powerOn || 'on'; break;
      case '--usb-wake': s.powerOn = 'asleep'; break;
      case '--power-off': s.powerOff = true; break;
      case '--no-home-remote': s.homeRemote = false; break;
      case '--remote-all': s.remoteOther = 'remote'; break;
      case '--no-remote-auto': s.remoteOther = 'pad'; break;
      case '--remote-app': s.apps[w[++i]] = true; break;
      case '--pad-app': s.apps[w[++i]] = false; break;
      case '--deadzone': s.deadzone = +w[++i]; break;
      case '--rumble': s.rumble = +w[++i]; break;
      case '--no-rumble': s.rumble = 0; break;
      case '--map':
        m = (w[++i] || '').split(':');
        /* the app shows a changed Guide button in its Guide settings */
        if (m[0] === 'guide') s.guide = s.guideHold = m[1] === 'none' ? 'off' : m[1] === 'guide' ? 'pass' : 'button:' + m[1];
        else s.maps.push({ from: m[0], to: m[1] });
        break;
      default: s.other.push(w[i]);
      }
    }
    return s;
  }

  function format(s) {
    var w = ['--pad', s.pad];
    if (s.guide !== 'pass') w.push('--guide', s.guide);
    if (s.guideHold !== 'pass') w.push('--guide-hold', s.guideHold);
    if (s.swap) w.push('--swap-ab');
    if (s.deadzone) w.push('--deadzone', s.deadzone);
    if (s.rumble !== 100) w.push('--rumble', s.rumble);
    if (s.powerOn) w.push(s.powerOn === 'asleep' ? '--usb-wake' : '--power-on');
    if (s.powerOff) w.push('--power-off');
    if (!s.homeRemote) w.push('--no-home-remote');
    if (s.remoteOther !== 'auto') w.push(s.remoteOther === 'remote' ? '--remote-all' : '--no-remote-auto');
    Object.keys(s.apps).forEach(function (id) { w.push(s.apps[id] ? '--remote-app' : '--pad-app', id); });
    s.maps.forEach(function (m) { w.push('--map', m.from + ':' + m.to); });
    return w.concat(s.other).join(' ');
  }

  return { parse: parse, format: format, defaults: defaults };
})();
if (typeof module !== 'undefined') module.exports = Options;
