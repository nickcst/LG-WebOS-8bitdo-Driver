/* Settings app. Talks to the driver's 8bitdo-start script through Homebrew Channel's root
 * "exec" service. Plain ES5-style code, because older TVs have old browsers. */
(function () {
  'use strict';

  var DIRS = '/var/lib/webosbrew/8bitdo /media/developer/8bitdo /home/root/8bitdo';
  var APP_ID = 'com.nickcst.eightbitdo';
  var SAVE_DELAY = 1200;        // a new controller type makes the controller drop out briefly
  var LEARN_MS = 12000;

  var RUMBLE = [[0, 'Off'], [25, 'Light'], [50, 'Medium'], [75, 'Strong'], [100, 'Full']];
  var DEADZONE = [0, 5, 10, 15, 20, 25, 30].map(function (n) { return [n, n ? n + '%' : 'Off']; });
  var EXTRAS = ['L4', 'R4', 'Left paddle', 'Right paddle'];
  /* the driver's button names, as printed on 8BitDo's Xbox-style controllers */
  var BUTTONS = [['a', 'A'], ['b', 'B'], ['x', 'X'], ['y', 'Y'], ['lb', 'LB'], ['rb', 'RB'], ['lt', 'LT'], ['rt', 'RT'],
    ['up', 'D-pad up'], ['down', 'D-pad down'], ['left', 'D-pad left'], ['right', 'D-pad right'],
    ['l3', 'Left stick click'], ['r3', 'Right stick click'], ['back', 'View'], ['start', 'Menu'], ['guide', 'Guide']];
  var TV_ACTIONS = { remote: 'TV remote on/off', volup: 'TV volume up', voldown: 'TV volume down', mute: 'TV mute' };
  /* what the same buttons are called on the emulated controller */
  var SONY = { a: 'Cross', b: 'Circle', x: 'Square', y: 'Triangle', lb: 'L1', rb: 'R1', lt: 'L2', rt: 'R2', l3: 'L3', r3: 'R3',
    back: 'Create', start: 'Options', guide: 'PS' };
  var LABELS = {
    '360': { back: 'Back', start: 'Start' }, dualsense: SONY, ds4: SONY,
    'switch': { a: 'B', b: 'A', x: 'Y', y: 'X', lb: 'L', rb: 'R', lt: 'ZL', rt: 'ZR', back: 'Minus', start: 'Plus', guide: 'Home' }
  };

  var $ = function (id) { return document.getElementById(id); };
  var screen = '';              // 'setup' or 'settings'
  var info = null;              // last status from the TV
  var set = Options.defaults();
  var saved = null;             // option string the driver runs with
  var focus = 0, items = [], dialog = null, busy = false, saveTimer = 0, saving = false;

  /* ------------------------------------------------------------ TV services */

  function exec(command, done) {
    var Bridge = window.PalmServiceBridge || window.WebOSServiceBridge, bridge, timer, over = false;
    function finish(err, out) {
      if (over) return;
      over = true;
      clearTimeout(timer);
      if (bridge && bridge.cancel) bridge.cancel();
      done(err, out || '');
    }
    if (!Bridge) { finish({ kind: 'nobridge', text: 'Not running on a TV' }); return; }
    bridge = new Bridge();
    timer = setTimeout(function () { finish({ kind: 'timeout', text: 'The TV did not answer in time' }); }, 60000);
    bridge.onservicecallback = function (msg) {
      var r;
      try { r = JSON.parse(msg); } catch (e) { r = { returnValue: false, errorText: String(msg) }; }
      if (r.returnValue === false) {
        if (r.stdoutString !== undefined)     // the command ran and failed
          finish({ kind: 'failed', text: (r.stderrString || r.stdoutString || r.errorText || '').trim() });
        else
          finish({ kind: /denied|allow/i.test(r.errorText) ? 'denied' : 'unreachable', text: r.errorText || '' });
        return;
      }
      finish(null, r.stdoutString || '');
    };
    bridge.call('luna://org.webosbrew.hbchannel.service/exec', JSON.stringify({ command: command }));
  }

  /* Run the installed 8bitdo-start with the given arguments. */
  function driver(args, done) {
    exec('for d in ' + DIRS + '; do [ -f $d/8bitdo-start ] || continue; ' +
      'grep -q "^status" $d/8bitdo-start || { echo \'{"old":true}\'; exit 0; }; ' +
      'sh $d/8bitdo-start ' + args + '; exit $?; done; echo \'{"missing":true}\'', done);
  }

  function bundleDir() {
    var path = decodeURIComponent(location.pathname).replace(/\/[^\/]*$/, '');
    return "'" + path.replace(/'/g, "'\\''") + "/driver'";
  }

  function newer(a, b) {        // is version a newer than b?
    var x = a.split('.'), y = b.split('.'), i;
    for (i = 0; i < 3; i++)
      if ((+x[i] || 0) !== (+y[i] || 0)) return (+x[i] || 0) > (+y[i] || 0);
    return false;
  }

  function refresh(done) {
    driver('status', function (err, out) {
      var r = null;
      if (!err) {
        try { r = JSON.parse(out); } catch (e) { err = { kind: 'failed', text: out }; }
      }
      if (done) done(err, r);
      else if (!busy && !saving && !saveTimer) show(err, r);
    });
  }

  function show(err, r) {
    if (err) { setup('error', err); return; }
    info = r;
    if (r.missing) { setup('install'); return; }
    if (r.old || newer(BUNDLED_VERSION, r.driver.version)) { setup('update'); return; }
    if (saved !== r.options || screen !== 'settings') {
      saved = r.options;
      set = Options.parse(r.options);
      if (!Controller.PADS[set.pad]) set.pad = 'series';
      settings();
    }
    showStatus();
  }

  /* ------------------------------------------------------------ small helpers */

  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined) e.textContent = text;
    return e;
  }

  var toastTimer;
  function toast(text) {
    $('toast').textContent = text;
    $('toast').className = 'show';
    clearTimeout(toastTimer);
    toastTimer = setTimeout(function () { $('toast').className = ''; }, 2600);
  }

  function status(kind, text) {
    $('status').className = kind;
    $('status').lastElementChild.textContent = text;
  }

  var hiddenAt = 0;
  var MODES = { xinput: 'X-input', dinput: 'D-input' }, modeRow;

  function showStatus() {
    var a = info.driver.adapters, ready, i;
    if (modeRow) modeRow.draw();
    for (i = 0; i < a.length; i++)
      if (a[i].state === 'xinput' || a[i].state === 'dinput') ready = a[i];
    $('art').className = ready && info.driver.running ? '' : 'off';
    if (!info.driver.running) status('warn', 'The driver is stopped');
    else if (ready) status('good', 'Controller connected');
    else if (!a.length) status('warn', 'Plug the adapter into the TV');
    else if (a.some(function (x) { return x.state === 'connecting'; })) status('warn', 'Connecting the controller');
    else if (a.some(function (x) { return x.state === 'idle'; })) status('warn', 'Turn the controller on');
    else status('warn', 'Switch the controller to X-input mode');
  }

  function drawPad() {
    var p = Controller.PADS[set.pad];
    document.body.setAttribute('data-pad', set.pad);
    $('art').innerHTML = Controller.svg(set.pad);
    $('pad-name').textContent = p.name;
    $('pad-note').textContent = p.note;
  }

  function mark(list, index) {
    list.forEach(function (it, i) { it.el.classList.toggle('focus', i === index); });
  }

  /* Pointer remote: hovering focuses, clicking activates. */
  function pointer(it, list, setFocus) {
    it.el.addEventListener('mouseover', function () { setFocus(list.indexOf(it)); });
    it.el.addEventListener('click', function () { if (it.enter) it.enter(); });
  }

  /* ------------------------------------------------------------ setup screen */

  var SETUP = {
    install: ['Install the driver', 'This TV does not have the 8BitDo driver yet. It starts by itself every time the TV turns on.', 'Install driver'],
    update: ['Update the driver', 'This app comes with a newer driver, which these settings need. Your current settings are kept.', 'Update driver'],
    denied: ['Homebrew Channel refused', 'This TV does not let the app use root access. webOS 26 blocks it; install the driver from a computer instead.', 'Try again'],
    unreachable: ['Homebrew Channel is not available', 'The app needs a rooted TV with Homebrew Channel. Open Homebrew Channel once and check that its root status is OK.', 'Try again'],
    failed: ['Something went wrong', '', 'Try again']
  };

  function setup(kind, err) {
    var t, box = el('div', 'setup'), btn, key = kind;
    if (err) key = SETUP[err.kind] ? err.kind : 'failed';
    if (screen === 'setup:' + key) return;
    screen = 'setup:' + key;
    t = SETUP[key];
    drawPad();
    $('art').className = 'off';
    status('warn', key === 'install' ? 'Driver not installed' : key === 'update' ? 'Driver update available' : 'Driver not reachable');
    box.appendChild(el('h2', '', t[0]));
    box.appendChild(el('p', '', t[1] || err.text || 'The TV gave no reason.'));
    btn = el('button', 'btn main', t[2]);
    box.appendChild(btn);
    $('panel').innerHTML = '';
    $('panel').appendChild(box);
    items = [{ el: btn, enter: function () { if (err) { screen = ''; status('', 'Checking the driver'); refresh(); } else install(btn, t[2]); } }];
    pointer(items[0], items, function () {});
    focus = 0;
    mark(items, 0);
  }

  function install(btn, label) {
    if (busy) return;
    busy = true;
    $('panel').firstChild.classList.add('busy');
    btn.textContent = 'Working on it';
    exec('sh ' + bundleDir() + '/install.sh 2>&1', function (err, out) {
      var warning = /WARNING: (\S+) looks like another/.exec(out);
      busy = false;
      $('panel').firstChild.classList.remove('busy');
      btn.textContent = label;
      if (err) { message('The driver could not be installed', err.text); return; }
      screen = '';
      refresh();
      if (warning)
        message('Another 8BitDo driver is installed', 'Two drivers fight over the adapter. Remove the other one, then restart the TV: ' + warning[1]);
      else
        toast('Driver ready');
    });
  }

  /* ------------------------------------------------------------ settings screen */

  function indexOf(list, value) {
    for (var i = 0; i < list.length; i++) if (list[i][0] === value) return i;
    return -1;
  }

  /* A row whose value is changed with left/right. */
  function pickRow(title, note, list, get, change) {
    var row = el('div', 'row'), label = el('div', 'label'), pick = el('div', 'pick'),
      prev = el('button', '', '\u2039'), next = el('button', '', '\u203a'), value = el('em'), sub = el('span'), it;
    prev.tabIndex = next.tabIndex = -1;
    label.appendChild(el('b', '', title));
    label.appendChild(sub);
    [prev, value, next].forEach(function (e) { pick.appendChild(e); });
    row.appendChild(label);
    row.appendChild(pick);
    function step(d) {
      var i = indexOf(list, get());
      if (i < 0) i = 0;         // a value set by hand that is not in the list
      if (list[i + d]) change(list[i + d][0]);
      it.draw();
    }
    it = {
      el: row, left: function () { step(-1); }, right: function () { step(1); },
      enter: function () { if (indexOf(list, get()) < list.length - 1) step(1); else { change(list[0][0]); it.draw(); } },
      draw: function () {
        var i = indexOf(list, get());
        value.textContent = i < 0 ? get() : list[i][1];
        sub.textContent = note;
        prev.className = i === 0 ? 'end' : '';
        next.className = i === list.length - 1 ? 'end' : '';
      }
    };
    prev.addEventListener('click', function (e) { e.stopPropagation(); it.left(); });
    next.addEventListener('click', function (e) { e.stopPropagation(); it.right(); });
    it.draw();
    return it;
  }

  function actionRow(title, note, enter) {
    var row = el('div', 'row'), label = el('div', 'label');
    label.appendChild(el('b', '', title));
    if (note) label.appendChild(el('span', '', note));
    row.appendChild(label);
    row.appendChild(el('div', 'go', '\u203a'));
    return { el: row, enter: enter };
  }

  function padStrip() {
    var strip = el('div'), cards = {}, it;
    strip.id = 'pads';
    Controller.ORDER.forEach(function (k) {
      var c = cards[k] = el('div', 'pad');
      c.innerHTML = Controller.svg(k).replace(/"g(\w+)"/, '"m$1"').replace(/#g(\w+)\)/, '#m$1)');
      c.appendChild(document.createTextNode(Controller.PADS[k].name.replace(' X|S', '')));
      c.addEventListener('click', function (e) { e.stopPropagation(); choose(k); });
      strip.appendChild(c);
    });
    function choose(k) {
      if (!k || k === set.pad) return;
      set.pad = k;
      it.draw();
      drawPad();
      save();
    }
    function step(d) { choose(Controller.ORDER[Controller.ORDER.indexOf(set.pad) + d]); }
    it = {
      el: strip, left: function () { step(-1); }, right: function () { step(1); },
      draw: function () { Controller.ORDER.forEach(function (k) { cards[k].classList.toggle('chosen', k === set.pad); }); }
    };
    it.draw();
    return it;
  }

  function setter(key) { return function (v) { set[key] = v; save(); }; }
  function getter(key) { return function () { return set[key]; }; }

  function appTitle(id) {
    return store('title:' + id) || id;
  }

  /* What a short (key "guide") or long ("guideHold") press of the Guide button does. */
  function guideRow(key, title, note, passName) {
    var it = actionRow(title, note, choose), value = el('em');
    it.el.insertBefore(value, it.el.lastElementChild);
    function name(v) {
      var i = v.indexOf(':'), arg = v.slice(i + 1);
      if (i > 0) return v.slice(0, i) === 'app' ? appTitle(arg) : targetName(arg);
      return { pass: passName, home: 'TV Home', off: 'Nothing' }[v] || v;
    }
    function apply(v) {
      set[key] = v;
      it.draw();
      save();
    }
    function choose() {
      var list = [['pass', passName], ['home', 'TV Home'], ['app', 'Open an app'], ['off', 'Nothing']], now = set[key];
      BUTTONS.forEach(function (b) { if (b[0] !== 'guide') list.push(['button:' + b[0], targetName(b[0])]); });
      listDialog(title, note, list, 4, function (v) {
        if (v === 'app') chooseApp(function (id) { apply('app:' + id); }, choose); else apply(v);
      }, Math.max(0, indexOf(list, now.slice(0, 4) === 'app:' ? 'app' : now)), true);
    }
    it.right = choose;
    it.draw = function () { value.textContent = name(set[key]); };
    it.draw();
    return it;
  }

  /* X-input or D-input is chosen on the controller; nothing the TV could send changes it. So lead
   * through it, and follow what the controller does. */
  function modeOf() {
    var it = actionRow('Controller mode', 'D-input is needed for L4, R4 and paddles.', function () {
      var now = adapterMode(), list = [];
      if (now !== 'dinput') list.push(['Switch to D-input', function () { switchOff('dinput'); }, true]);
      if (now !== 'xinput') list.push(['Switch to X-input', function () { switchOff('xinput'); }, !list.length]);
      list.push(['Close', closeDialog]);
      buttons(openDialog(now ? 'The controller is in ' + MODES[now] + ' mode' : 'The controller is off',
        'D-input has L4, R4 and the paddles as buttons of their own. X-input (Xpad) is what most controllers start in. ' +
        'The mode is chosen while the controller is turned on; these steps show you how.'), list);
    }), value = el('em');
    it.el.insertBefore(value, it.el.lastElementChild);
    it.draw = function () {
      var a = info && info.driver ? info.driver.adapters : [];
      value.textContent = MODES[adapterMode()] || (!a.length ? 'No adapter' :
        a.some(function (x) { return x.state === 'connecting'; }) ? 'Connecting' : 'Off');
    };
    it.draw();
    return it;
  }

  /* The USB ports with a connected controller, and its mode. */
  function connected() {
    var on = {};
    (info && info.driver ? info.driver.adapters : []).forEach(function (a) {
      if (a.state === 'xinput' || a.state === 'dinput') on[a.port] = a.state;
    });
    return on;
  }

  /* While dialog d is open, tell done() which controllers are connected, and keep their Home buttons
   * from doing anything on the TV. Adapters change more than once, so only what stays counts. */
  function follow(d, done) {
    var timer, last;
    d.stay = true;
    d.box.insertBefore(el('div', 'pulse'), d.box.lastElementChild);
    d.closed = function () { clearTimeout(timer); };
    (function poll() {
      driver('quiet', function (err, out) {
        var on, r = null, text;
        if (dialog !== d) return;
        try { r = JSON.parse(out); } catch (e) { /* ask again */ }
        if (r && r.driver) {
          info = r;
          showStatus();
          on = connected();
          text = JSON.stringify(on);
          if (text === last) done(on);
          last = text;
        }
        if (dialog === d) timer = setTimeout(poll, 700);
      });
    })();
  }

  /* One of the ports in a that is not in b, or, with modes, that has another mode there. */
  function missing(a, b, modes) {
    return Object.keys(a).filter(function (p) { return modes ? a[p] !== b[p] : !b[p]; })[0];
  }

  var STUCK_MS = 20000;
  var HOLD_HOME = 'Hold its Home button for about 3 seconds, until its lights go out. ';

  function switchOff(to) {
    var d, before = connected();
    if (!adapterMode()) { switchOn(to, {}); return; }
    d = openDialog('1. Turn the controller off', HOLD_HOME + 'The TV stays on. ' +
      'If this page does not change then, go on anyway: ' + (to === 'dinput' ? 'hold B and press Home.' : 'press Home.'));
    buttons(d, [['Cancel', closeDialog]]);
    follow(d, function (on) {
      var port = missing(on, before, true);
      if (port) switched(to, on[port]);         // already on again
      else if (missing(before, on)) switchOn(to, on);
    });
  }

  function switchOn(to, others) {       // others: controllers that were on already
    var start = Date.now(), d = to === 'dinput' ?
      openDialog('2. Hold B and press Home', 'Take the controller off its charging dock first. Keep holding B until this page changes.') :
      openDialog('2. Press Home', 'Turn the controller on with Home alone, without holding another button.');
    buttons(d, [['Cancel', closeDialog]]);
    d.back = function () {};            // B is held on purpose
    follow(d, function (on) {
      var port = missing(on, others, true);
      if (port) switched(to, on[port]);
      else if (Date.now() - start > STUCK_MS) d.box.querySelector('p').textContent = 'The adapter does not see the controller. ' +
        'If its lights are on, hold Home until they go out. Unplug the adapter, plug it in again, then ' +
        (to === 'dinput' ? 'hold B and press Home.' : 'press Home.');
      others = on;
    });
  }

  function switched(to, mode) {
    var ok = mode === to,
      e = openDialog(ok ? 'Done: ' + MODES[to] + ' mode' : 'The controller started in ' + MODES[mode] + ' mode',
        ok ? to === 'dinput' ? 'If it starts in X-input mode the next time you turn it on, do this again.' : '' :
          to === 'dinput' ? 'Press and hold B first, then press Home, and keep holding B. If it never works, the controller and its ' +
          'adapter may need an update from 8BitDo.' : 'Try again. Some controllers want you to hold X while you press Home.');
    buttons(e, ok ? [['Close', closeDialog, true]] : [['Try again', function () { switchOff(to); }, true], ['Close', closeDialog]]);
    e.back = function () {};
    setTimeout(function () { e.back = closeDialog; }, 2500);
  }

  function offHelp() {
    var d, before = connected();
    if (!adapterMode()) { toast('The controller is off'); return; }
    d = openDialog('Turn the controller off', HOLD_HOME + 'The TV stays on as long as this page is open. ' +
      (set.powerOff ? 'Anywhere else, hold B together with Home to leave the TV on. ' : '') +
      'If you do not use the controller, it turns itself off after a while, usually 15 minutes.');
    buttons(d, [['Close', closeDialog, true]]);
    follow(d, function (on) { if (missing(before, on)) { closeDialog(); toast('The controller is off'); } });
  }

  /* The name of a button on the emulated controller. */
  function targetName(t) {
    var own = LABELS[set.pad] || {};
    if (t === 'none') return 'Nothing';
    if (TV_ACTIONS[t]) return TV_ACTIONS[t];
    return own[t] || BUTTONS[indexOf(BUTTONS, t)][1];
  }

  function mapOf(from) {
    for (var i = 0; i < set.maps.length; i++) if (set.maps[i].from === from) return i;
    return -1;
  }

  /* What a standard button does unless it is assigned otherwise. */
  function usual(b) {
    return set.swap ? { a: 'b', b: 'a', x: 'y', y: 'x' }[b] || b : b;
  }

  /* Extra buttons are named by the user's choice in the layout; the driver only knows their position. */
  function store(key, value) {
    try {
      if (value === undefined) return localStorage.getItem(key);
      if (value === null) localStorage.removeItem(key); else localStorage.setItem(key, value);
    } catch (e) { /* names are lost, assignments are not */ }
    return null;
  }

  function settings(keep) {
    var rows = el('div'), at = keep ? focus : 0;
    rows.id = 'rows';
    screen = 'settings';
    items = [];
    function add(it) { items.push(it); rows.appendChild(it.el); }
    function group(text) { rows.appendChild(el('div', 'group', text)); }
    drawPad();
    add(padStrip());
    add(guideRow('guide', 'Guide button, short press', 'What happens when you press it.', 'TV default'));
    add(guideRow('guideHold', 'Guide button, long press', 'What happens when you hold it.', 'Send to app'));
    add(pickRow('Swap A and B', 'Also swaps X and Y, for a Nintendo-style layout.', [[false, 'Off'], [true, 'On']], getter('swap'), setter('swap')));
    add(pickRow('Rumble', 'How strongly the controller vibrates.', RUMBLE, getter('rumble'), setter('rumble')));
    add(pickRow('Stick dead zone', 'Raise this if a stick drifts by itself.', DEADZONE, getter('deadzone'), setter('deadzone')));
    add(actionRow('Test controller', 'See every button, stick and trigger work, and try the rumble.', testController));
    add(actionRow('Button layout', set.maps.length ? set.maps.length + (set.maps.length === 1 ? ' button' : ' buttons') + ' changed' :
      'Change any button, L4, R4 and paddles too, or use one for TV volume.', function () { layout(0); }));
    add(modeRow = modeOf());
    add(actionRow('Turn the controller off', 'How to do it, with the TV staying on.', offHelp));
    group('TV');
    add(pickRow('Controller turns the TV on', 'Needs Quick Start+. Try \u201cAlso asleep\u201d if On does not work; not every TV allows it.',
      [[false, 'Off'], ['on', 'On'], ['asleep', 'Also asleep']], getter('powerOn'), setter('powerOn')));
    add(pickRow('Controller turns the TV off', 'When you hold Home to turn it off. To leave the TV on, hold B as well.',
      [[false, 'Off'], [true, 'On']], getter('powerOff'), setter('powerOff')));
    add(pickRow('Remote control on Home', 'On the Home screen the controller acts like the TV remote, which always works there.',
      [[false, 'Off'], [true, 'On']], getter('homeRemote'), setter('homeRemote')));
    add(remoteRow());
    group('Driver');
    add(actionRow('Diagnostics', 'What the TV sees, and the driver\u2019s log.', diagnostics));
    add(actionRow('Restart driver', 'Try this if the controller stops responding.', restart));
    add(actionRow('Remove driver', 'Version ' + info.driver.version, remove));
    $('panel').innerHTML = '';
    $('panel').appendChild(rows);
    items.forEach(function (it) { pointer(it, items, function (i) { if (!dialog) moveTo(i, true); }); });
    moveTo(Math.min(at, items.length - 1));
  }

  function moveTo(i, byPointer) {
    var rows = $('rows'), e, max, y;
    if (i < 0 || i >= items.length) return;
    focus = i;
    mark(items, i);
    if (!rows || byPointer) return;     // do not scroll under the pointer
    e = items[i].el;
    max = Math.max(0, rows.offsetHeight - 952);
    y = Math.min(max, Math.max(0, e.offsetTop - rows.offsetTop + e.offsetHeight / 2 - 480));
    rows.style.transform = 'translateY(' + -y + 'px)';
  }

  function scrollBy(d) {        // the pointer remote's wheel
    if (screen === 'settings' && !dialog) moveTo(Math.max(0, Math.min(items.length - 1, focus + d)));
  }

  function save() {
    clearTimeout(saveTimer);
    saveTimer = setTimeout(commit, SAVE_DELAY);
  }

  function commit() {
    var text = Options.format(set);
    saveTimer = 0;
    if (saving) { save(); return; }     // one restart at a time
    if (text === saved) return;
    saving = true;
    driver('set ' + text, function (err) {
      saving = false;
      if (err) {
        message('The settings were not saved', err.text);
        screen = '';                    // show what the driver really uses
        refresh();
        return;
      }
      saved = text;
      toast('Saved');
    });
  }

  /* ------------------------------------------------------------ dialogs */

  function openDialog(title, text, wide) {
    var box = el('div', 'box' + (wide ? ' wide' : ''));
    if (dialog && dialog.closed) dialog.closed();
    box.appendChild(el('h2', '', title));
    if (text) box.appendChild(el('p', '', text));
    $('dialog').innerHTML = '';
    $('dialog').appendChild(box);
    $('dialog').hidden = false;
    dialog = { box: box, items: [], focus: 0, columns: 1 };
    return dialog;
  }

  function closeDialog() {
    var d = dialog;
    dialog = null;
    $('dialog').hidden = true;
    if (d && d.closed) d.closed();
  }

  function dialogFocus(i) {
    var d = dialog, e, list;
    if (i < 0 || i >= d.items.length) return;
    d.focus = i;
    mark(d.items, i);
    e = d.items[i].el;
    list = e.parentNode;
    if (list.classList.contains('list'))
      list.scrollTop = e.offsetTop - list.clientHeight / 2 + e.offsetHeight / 2;
  }

  function buttons(d, list) {   // [label, action, main]
    var bar = el('div', 'actions');
    list.forEach(function (b) {
      var it = { el: el('button', 'btn' + (b[2] ? ' main' : ''), b[0]), enter: b[1] };
      bar.appendChild(it.el);
      d.items.push(it);
      pointer(it, d.items, function (i) { if (dialog === d) dialogFocus(i); });
    });
    d.box.appendChild(bar);
    d.columns = list.length;
    dialogFocus(0);
  }

  function message(title, text) {
    buttons(openDialog(title, text), [['Close', closeDialog, true]]);
  }

  /* entries: [value, label, small text, highlighted] */
  function listDialog(title, text, entries, columns, chosen, at, wide) {
    var d = openDialog(title, text, wide), list = el('div', 'list' + (columns > 1 ? ' grid' : ''));
    entries.forEach(function (x) {
      var it = { el: el('div', 'item', x[1]), enter: function () { closeDialog(); chosen(x[0], x[1]); } };
      if (x[2]) it.el.appendChild(el('small', '', x[2]));
      if (x[3]) it.el.classList.add('changed');
      list.appendChild(it.el);
      d.items.push(it);
      pointer(it, d.items, function (i) {
        if (dialog === d) { d.focus = i; mark(d.items, i); }
      });
    });
    list.addEventListener('wheel', function (e) { list.scrollTop += e.deltaY > 0 ? 160 : -160; });
    d.box.appendChild(list);
    d.columns = columns;
    dialogFocus(at || 0);
    return d;
  }

  /* Loads the apps as [id, title] for loaded(); the dialog titled so is open meanwhile. */
  function loadApps(title, back, loaded) {
    var d = openDialog(title, 'Loading the app list');
    d.back = back;
    exec("luna-send -n 1 luna://com.webos.applicationManager/listApps '{}'", function (err, out) {
      var apps = [];
      if (dialog !== d) return;         // closed in the meantime
      try {
        apps = JSON.parse(out).apps.filter(function (a) {
          return a.visible !== false && a.title && /^[\w.-]+$/.test(a.id);
        }).map(function (a) { return [a.id, a.title]; });
      } catch (e) { /* reported below */ }
      if (!apps.length) { message('The app list could not be loaded', err ? err.text : ''); return; }
      apps.sort(function (a, b) { return a[1].toLowerCase() < b[1].toLowerCase() ? -1 : 1; });
      loaded(apps);
    });
  }

  function chooseApp(chosen, back) {
    loadApps('Which app should open?', back, function (apps) {
      apps = apps.map(function (a) { return [a[0], a[1], a[0] === APP_ID ? 'This app' : '']; });
      listDialog('Which app should open?', '', apps, 1, function (id, title) {
        store('title:' + id, title);
        chosen(id);
      }).back = back;
    });
  }

  /* In which apps the controller acts as the TV remote. set.apps holds those with a choice of their own. */
  function remoteRow() {
    var NAMES = { auto: 'Automatic', remote: 'Remote', pad: 'Controller' }, NEXT = { auto: 'remote', remote: 'pad', pad: 'auto' };
    var title = 'Remote control in apps', it = actionRow(title, 'Automatic: in apps that do not support controllers.', function () {
      loadApps(title, closeDialog, function (apps) {
        var d, ids;
        apps = apps.filter(function (a) { return a[0] !== APP_ID && a[0] !== 'com.webos.app.home'; });
        apps.unshift(['', 'All other apps']);
        ids = apps.map(function (a) { return a[0]; });
        d = listDialog(title, 'If an app gets it wrong, press A on it to change it. Press B when you are done.',
          apps.map(function (a) { return [a[0], a[1], ' ']; }), 4, function () {}, 0, true);
        function own(id) { return id in set.apps ? set.apps[id] ? 'remote' : 'pad' : 'auto'; }
        function draw() {
          d.items.forEach(function (item, i) {
            var v = ids[i] ? own(ids[i]) : set.remoteOther;
            item.el.lastElementChild.textContent = ids[i] && v === 'auto' ? 'Like all others' : NAMES[v];
            item.el.classList.toggle('changed', v !== 'auto');
          });
        }
        d.items.forEach(function (item, i) {
          item.enter = function () {
            var id = ids[i], v;
            if (!id) {
              set.remoteOther = NEXT[set.remoteOther];
            } else {
              v = NEXT[own(id)];
              if (v === 'auto') delete set.apps[id]; else set.apps[id] = v === 'remote';
            }
            draw();
            it.draw();
            save();
          };
        });
        draw();
      });
    }), value = el('em');
    it.el.insertBefore(value, it.el.lastElementChild);
    it.draw = function () {
      var n = Object.keys(set.apps).length;
      value.textContent = NAMES[set.remoteOther] + (n ? ', ' + n + ' set' : '');
    };
    it.draw();
    return it;
  }

  /* All buttons with what they do. */
  function layout(at) {
    var entries, known = {};
    /* the Guide button has its own settings */
    entries = BUTTONS.filter(function (b) { return b[0] !== 'guide'; }).map(function (b) {
      var m = mapOf(b[0]);
      return [b[0], b[1], targetName(m < 0 ? usual(b[0]) : set.maps[m].to), m >= 0];
    });
    EXTRAS.forEach(function (name) {
      var from = store('extra:' + name), m = from ? mapOf(from) : -1;
      if (m >= 0) known[from] = true;
      entries.push(['extra:' + name, name, m < 0 ? 'Not set' : targetName(set.maps[m].to), m >= 0]);
    });
    /* assigned, but their name is unknown: set by hand, or the app was reinstalled */
    set.maps.forEach(function (m) {
      if (/^[xk]\d?/.test(m.from) && indexOf(BUTTONS, m.from) < 0 && !known[m.from])
        entries.push([m.from, 'Extra ' + m.from, targetName(m.to), true]);
    });
    entries.push(['reset', 'Reset all', '', false]);
    listDialog('Button layout', 'Choose a button to change what it does.', entries, 4, function (from) {
      var i = indexOf(entries, from), name = entries[i][1];
      if (from === 'reset') {
        set.maps = [];
        changed(0);
      } else if (from.slice(0, 6) !== 'extra:') {
        assign(from, name, i);
      } else if (entries[i][3]) {
        assign(store(from), name, i);
      } else {
        learn(name, i);
      }
    }, at, true);
  }

  function changed(at) {
    settings(true);
    save();
    layout(at);
  }

  function assign(from, name, at) {
    var standard = indexOf(BUTTONS, from) >= 0, m = mapOf(from), now = m < 0 ? (standard ? 'reset' : '') : set.maps[m].to;
    var list = BUTTONS.map(function (b) { return [b[0], targetName(b[0])]; });
    list.push(['none', 'Nothing']);
    list.push(['reset', standard ? 'Standard' : 'Not set']);
    Object.keys(TV_ACTIONS).forEach(function (t) { list.push([t, TV_ACTIONS[t]]); });
    listDialog(name + ' acts as', '', list, 4, function (to) {
      if (m >= 0) set.maps.splice(m, 1);
      if (to !== 'reset') set.maps.push({ from: from, to: to });
      changed(at);
    }, Math.max(0, indexOf(list, now)), true).back = function () { layout(at); };
  }

  /* Wait until the driver reports a button that a standard controller does not have. */
  function learn(name, at) {
    var d, timer, end, start = null;
    d = openDialog('Press ' + name + ' now', adapterMode() === 'xinput' ?
      'If the TV does not see it, or it acts like another button, the controller has to be in D-input mode: turn it off, ' +
      'then hold B while you turn it on again.' :
      'Press and release it. The app waits a few seconds.');
    d.box.appendChild(el('div', 'pulse'));
    buttons(d, [['Cancel', function () { layout(at); }]]);
    d.back = function () { layout(at); };
    d.closed = function () { clearTimeout(timer); };
    end = Date.now() + LEARN_MS;
    (function poll() {
      if (saveTimer || saving) {        // the driver is about to restart
        end = Date.now() + LEARN_MS;
        timer = setTimeout(poll, 400);
        return;
      }
      refresh(function (err, r) {
        var x = r && r.driver;
        if (dialog !== d) return;
        if (x && start === null) start = x.extraCount;
        if (x && x.extraCount !== start && x.extra) {
          EXTRAS.forEach(function (n) { if (store('extra:' + n) === x.extra) store('extra:' + n, null); });
          store('extra:' + name, x.extra);
          assign(x.extra, name, at);
          return;
        }
        if (Date.now() > end) { notSeen(name, at); return; }
        timer = setTimeout(poll, 400);
      });
    })();
  }

  /* 'xinput' or 'dinput', or undefined without a controller. */
  function adapterMode() {
    var a = info && info.driver ? info.driver.adapters : [], i;
    for (i = 0; i < a.length; i++)
      if (a[i].state === 'xinput' || a[i].state === 'dinput') return a[i].state;
  }

  function notSeen(name, at) {
    var d = openDialog('The TV did not see ' + name,
      adapterMode() === 'dinput' ?
      'The controller is in D-input mode, but this button did not arrive as a button of its own. If you assigned it on the ' +
      'controller or in 8BitDo\u2019s software, clear that first. An update of the controller and its adapter can help too.' :
      'In X-input mode the controller hides its extra buttons from the TV. Turn it off, then hold B while you turn it on: that is ' +
      'D-input mode on most models with a 2.4 GHz adapter. If that does not work, update the controller and its adapter, or ' +
      'assign the button on the controller itself.');
    buttons(d, [['Try again', function () { learn(name, at); }, true], ['Back', function () { layout(at); }]]);
    d.back = function () { layout(at); };
  }

  /* ------------------------------------------------------------ controller test */

  /* In the order of the Gamepad API, which the driver's "test" command shares. */
  var TEST_ORDER = ['a', 'b', 'x', 'y', 'lb', 'rb', 'lt', 'rt', 'back', 'start', 'l3', 'r3', 'up', 'down', 'left', 'right', 'guide'];
  var HOLD_B_MS = 3000;
  /* Controller presses also arrive as remote-control keys, a little before or after their state. */
  var KEY_DELAY = 400, KEY_WINDOW = 900;

  /* What ends the test when it is held: what the controller's B does, and whatever acts as B. Start if
   * neither is a button that the test can see. */
  function leaveButtons() {
    var m = mapOf('b'), to = m < 0 ? usual('b') : set.maps[m].to, list = [];
    if (TEST_ORDER.indexOf(to) >= 0) list.push(TEST_ORDER.indexOf(to));
    if (to !== 'b' && (set.swap && mapOf('a') < 0 || set.maps.some(function (x) { return x.to === 'b'; }))) list.push(1);
    return list.length ? list : [TEST_ORDER.indexOf('start')];
  }

  function testController() {
    var d, left, right, grid, hint, sticks, chips = [], seen = {}, count = 0, timer, key = '0',
      active = 0, heldA = true, heldB = 0, rumbling = false, pulled = [false, false], live = null, lastPads = 0, leavers, leaveName, leaving;
    if (saveTimer || saving) { toast('Saving first'); setTimeout(function () { if (!dialog) testController(); }, 1500); return; }
    d = openDialog('Test controller', 'Press every button, move both sticks, and press A or pull LT or RT to feel the rumble.', true);
    d.box.classList.add('test');
    leavers = leaveButtons();
    leaveName = leavers[0] === TEST_ORDER.indexOf('start') && mapOf('b') >= 0 ? targetName('start') : 'B';
    leaving = el('p', 'leave');
    d.box.appendChild(leaving);
    sayLeave(0);
    left = el('div', 'test-art');
    left.innerHTML = Controller.svg(set.pad);
    right = el('div');
    grid = el('div', 'chips');
    TEST_ORDER.forEach(function (b, i) {
      chips[i] = el('div', 'chip');
      chips[i].appendChild(el('i'));
      chips[i].appendChild(el('span', '', targetName(b)));
      grid.appendChild(chips[i]);
    });
    sticks = ['Left stick', 'Right stick'].map(function (name) {
      var s = el('div', 'stick-test'), plot = el('div', 'plot'), dot = el('i'), text = el('span', '', '0, 0');
      plot.appendChild(dot);
      s.appendChild(plot);
      s.appendChild(el('b', '', name));
      s.appendChild(text);
      return { el: s, dot: dot, text: text };
    });
    var pair = el('div', 'sticks');
    sticks.forEach(function (s) { pair.appendChild(s.el); });
    right.appendChild(grid);
    var body = el('div', 'test-body'), lower = el('div');
    lower.appendChild(left);
    lower.appendChild(pair);
    body.appendChild(lower);
    body.appendChild(right);
    d.box.appendChild(body);
    hint = el('p', 'hint');
    d.box.appendChild(hint);
    buttons(d, [['Rumble left', function () { rumble(100, 0); }], ['Rumble right', function () { rumble(0, 100); }],
      ['Rumble both', function () { rumble(100, 100); }], ['Done', closeDialog, true]]);
    d.closed = function () { clearTimeout(timer); };

    function say(text) {
      hint.textContent = text || count + ' of ' + chips.length + ' tested. Press Guide last: it still does what you set.';
    }

    function sayLeave(held) {
      var text = held > 300 ? 'Keep holding to close: ' + Math.ceil((HOLD_B_MS - held) / 1000) :
        'To close, hold ' + leaveName + ' on the controller for 3 seconds';
      if (leaving.textContent !== text) leaving.textContent = text;
      leaving.classList.toggle('on', held > 300);
    }

    function rumble(strong, weak) {
      if (rumbling) return;
      if (!set.rumble) { say('Rumble is off in the settings.'); return; }
      rumbling = true;
      driver('rumble ' + strong + ' ' + weak, function (err) {
        rumbling = false;
        if (dialog !== d) return;
        if (err) hint.textContent = (/not available/.test(err.text) ? 'This connection has no rumble. Switch the controller to X-input mode.' : 'Rumble failed: ' + err.text);
        else toast('Rumble sent');
      });
    }

    /* buttons: 0..1, axes: -1..1 */
    d.input = function (pad) {
      var any = false;
      live = pad;
      Controller.update(left, pad);
      chips.forEach(function (c, i) {
        var b = pad && pad.buttons[i], v = b ? b.value || (b.pressed ? 1 : 0) : 0;
        c.classList.toggle('on', v > 0.15);
        c.firstChild.style.width = Math.round(v * 100) + '%';
        if (v > 0.15) {
          any = true;
          if (i === 0 && !heldA && d.focus < 3) d.items[d.focus].enter();
          if (!seen[i]) { seen[i] = true; count++; c.classList.add('seen'); say(); }
        }
        if (i === 6 || i === 7) {
          if (v > 0.6 && !pulled[i - 6]) rumble(i === 6 ? 100 : 0, i === 6 ? 0 : 100);
          pulled[i - 6] = v > 0.6 || (pulled[i - 6] && v > 0.3);
        }
      });
      sticks.forEach(function (s, i) {
        var x = pad ? pad.axes[i * 2] || 0 : 0, y = pad ? pad.axes[i * 2 + 1] || 0 : 0;
        s.dot.style.transform = 'translate(' + (x * 62).toFixed(1) + 'px,' + (y * 62).toFixed(1) + 'px)';
        s.text.textContent = Math.round(x * 100) + ', ' + Math.round(y * 100);
        if (Math.abs(x) > 0.4 || Math.abs(y) > 0.4) any = true;       // sticks move the focus as well
      });
      heldA = !!(pad && pad.buttons[0] && pad.buttons[0].pressed);
      if (any) active = Date.now();
      if (pad && leavers.some(function (i) { return pad.buttons[i] && pad.buttons[i].pressed; })) {
        heldB = heldB || Date.now();
        if (Date.now() - heldB >= HOLD_B_MS) { closeDialog(); ignoreKeysUntil = Date.now() + 1000; return; }
      } else {
        heldB = 0;
      }
      sayLeave(heldB ? Date.now() - heldB : 0);
    };
    /* The driver reports only changes, so time has to pass here for a held button. */
    d.tick = function () { if (live) d.input(live); };

    d.key = function (e, handle) {
      if (e.repeat && e.keyCode === 13) return;
      setTimeout(function () {
        if (dialog === d && Date.now() - active > KEY_WINDOW) handle();
      }, KEY_DELAY);
    };

    (function poll() {
      if (document.hidden) { timer = setTimeout(poll, 500); return; }
      driver('test ' + key, function (err, out) {
        var r = null, p;
        if (dialog !== d) return;
        try { r = JSON.parse(out); } catch (x) { /* reported below */ }
        if (err || !r || !r.pads) {
          say('The driver did not answer. ' + (err ? err.text : ''));
          timer = setTimeout(poll, 1500);
          return;
        }
        key = r.key;
        p = r.pads.filter(function (q) { return q.buttons.some(Boolean); })[0] || r.pads[0];
        if (!p) {
          say('No controller found. Turn it on, and it shows up here.');
          d.input(null);
        } else {
          if (!lastPads) say();
          if (!d.browserPad) d.input({
            buttons: p.buttons.map(function (v) { return { value: v / 100, pressed: v > 15 }; }),
            axes: p.axes.map(function (v) { return v / 100; })
          });
        }
        lastPads = r.pads.length;
        /* every call starts a program on the TV */
        timer = setTimeout(poll, !r.pads.length || d.browserPad ? 1000 : 50);
      });
    })();
    say('Looking for the controller');
  }

  function diagnostics() {
    var d = openDialog('Diagnostics', '', true), log = el('div', 'log', 'Loading');
    d.box.appendChild(log);
    d.scroll = log;
    buttons(d, [['Close', closeDialog, true]]);
    exec('for d in ' + DIRS + '; do [ -x $d/8bitdo-driver ] && $d/8bitdo-driver probe && echo && echo "History:" && tail -n 40 $d/history; done; ' +
      'echo; echo "Log:"; tail -n 40 /tmp/8bitdo-driver.log', function (err, out) {
      log.textContent = err ? err.text : out;
    });
  }

  function restart() {
    toast('Restarting');
    driver('restart', function (err) {
      if (err) message('The driver did not restart', err.text);
      else { toast('Driver restarted'); refresh(); }
    });
  }

  function remove() {
    buttons(openDialog('Remove the driver?', 'The controller stops working through its adapter, and your settings are deleted.'), [
      ['Keep it', closeDialog, true],
      ['Remove', function () {
        closeDialog();
        clearTimeout(saveTimer);
        saveTimer = 0;
        exec('sh ' + bundleDir() + '/uninstall.sh 2>&1', function (err) {
          if (err) message('The driver was not removed', err.text);
          else { set = Options.defaults(); saved = null; refresh(); }
        });
      }]
    ]);
  }

  /* ------------------------------------------------------------ input */

  document.addEventListener('keydown', function (e) {
    var k = e.keyCode, back = k === 461 || k === 27, d = dialog;
    if (k < 37 && k !== 13 && !back) return;
    if (!back && k !== 13 && k > 40) return;
    e.preventDefault();
    if (Date.now() < ignoreKeysUntil) { ignoreKeysUntil = Date.now() + 1000; return; }
    if (!(d && d.key) && !fresh(k, 'tv')) return;
    if (d && d.key) d.key(e, function () { pressed(k, back, false); }); else pressed(k, back, e.repeat);
  });

  function pressed(k, back, repeat) {
    var d = dialog, it, i;
    if (back) {
      if (d) { if (d.back) d.back(); else closeDialog(); return; }
      /* not platformBack(): the TV's own question does not listen to controllers */
      if (!repeat) buttons(openDialog('Close the app?', 'The driver keeps running.'), [
        ['Close', function () { closeDialog(); quit(); }, true], ['Stay', closeDialog]]);
      return;
    }
    if (d) {
      i = d.focus;
      if (k === 13) { if (!repeat && d.items[i]) d.items[i].enter(); return; }
      if (d.scroll && (k === 38 || k === 40)) { d.scroll.scrollTop += k === 40 ? 160 : -160; return; }
      if (k === 37 && d.columns > 1 && i % d.columns) dialogFocus(i - 1);
      if (k === 39 && d.columns > 1 && (i + 1) % d.columns) dialogFocus(i + 1);
      if (k === 38) dialogFocus(i - d.columns);
      if (k === 40) dialogFocus(i + d.columns < d.items.length ? i + d.columns :
        Math.floor(i / d.columns) < Math.floor((d.items.length - 1) / d.columns) ? d.items.length - 1 : i);
      return;
    }
    it = items[focus];
    if (!it) return;
    if (k === 38) moveTo(focus - 1);
    if (k === 40) moveTo(focus + 1);
    if (k === 37 && it.left) it.left();
    if (k === 39 && it.right) it.right();
    if (k === 13 && it.enter && !repeat) it.enter();
  }
  $('panel').addEventListener('wheel', function (e) { scrollBy(e.deltaY > 0 ? 1 : -1); });

  /* The TV turns controller buttons into remote-control keys, but not always. So the app also reads
   * the controller itself; whichever comes second for the same press is dropped. */
  var ignoreKeysUntil = 0, last = {}, padHeld = {}, padRepeats = 0, frameId = 0;
  function fresh(k, source) {
    var l, now = Date.now();
    if (k === 27) k = 461;
    l = last[k];
    if (l && l.source !== source && now - l.time < 350) return false;
    last[k] = { source: source, time: now };
    return true;
  }

  function navigate(pad) {
    var x = pad ? pad.axes[0] : 0, y = pad ? pad.axes[1] : 0, now = Date.now();
    function down(i) { return !!(pad && pad.buttons[i] && pad.buttons[i].pressed); }
    [[38, down(12) || y < -0.6], [40, down(13) || y > 0.6], [37, down(14) || x < -0.6], [39, down(15) || x > 0.6],
      [13, down(0)], [461, down(1)]].forEach(function (n) {
      var k = n[0], again = padHeld[k] && now >= padHeld[k] && k < 41 && k > 36;
      if (!n[1]) { padHeld[k] = 0; return; }
      if (!padHeld[k]) padRepeats = 0;
      if (padHeld[k] && !again || padRepeats > 40) return;              // stuck?
      if (again) padRepeats++;
      padHeld[k] = now + (again ? 130 : 400);
      if (dialog && dialog.input) return;               // the controller test
      if (fresh(k, 'pad')) pressed(k, k === 461, again);
    });
  }

  function animate() {
    cancelAnimationFrame(frameId);
    frameId = requestAnimationFrame(frame);
  }

  function frame() {
    var list = navigator.getGamepads ? navigator.getGamepads() : [], pad = null, i;
    for (i = 0; i < list.length; i++)
      if (list[i] && list[i].connected !== false && list[i].mapping === 'standard' &&
          (!pad || list[i].timestamp > pad.timestamp)) pad = list[i];     // not one that was replaced
    Controller.update($('art'), pad);
    if (dialog && dialog.input) {
      dialog.browserPad = !!pad;        // smoother than asking the driver, where the TV has it
      if (pad) dialog.input(pad); else dialog.tick();
    }
    navigate(pad);
    if (!document.hidden) animate();
  }

  /* The TV stops turning controller presses into keys for an app that reads the controller itself,
   * and Home needs those keys. So do not stay in the background: end, once nothing is under way. */
  function leave() {
    if (!document.hidden) return;
    if (dialog && dialog.stay && Date.now() - hiddenAt < 20000) {     // the TV's own message about the controller?
      setTimeout(leave, 1000);
      return;
    }
    if (!finished()) { setTimeout(leave, 300); return; }
    window.close();
  }

  function finished() {                 // do not lose the last change
    if (saveTimer) { clearTimeout(saveTimer); commit(); }
    return !saving && !busy;
  }

  function quit() {
    if (finished()) window.close(); else setTimeout(quit, 300);
  }

  document.addEventListener('visibilitychange', function () {
    if (document.hidden) { hiddenAt = Date.now(); cancelAnimationFrame(frameId); leave(); return; }
    refresh();
    animate();
  });
  setInterval(function () { if (!document.hidden && !dialog && screen === 'settings') refresh(); }, 4000);

  drawPad();
  $('art').className = 'off';
  refresh();
  animate();
})();
