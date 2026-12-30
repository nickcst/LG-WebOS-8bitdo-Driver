/* Settings app. Talks to the driver's 8bitdo-start script through Homebrew Channel's root
 * "exec" service. Plain ES5-style code, because older TVs have old browsers. */
(function () {
  'use strict';

  var DIRS = '/var/lib/webosbrew/8bitdo /media/developer/8bitdo /home/root/8bitdo';
  var APP_ID = 'com.nickcst.eightbitdo';
  var SAVE_DELAY = 1200;        // the controller drops out briefly when the driver restarts
  var LEARN_MS = 12000;

  var RUMBLE = [[0, 'Off'], [25, 'Light'], [50, 'Medium'], [75, 'Strong'], [100, 'Full']];
  var DEADZONE = [0, 5, 10, 15, 20, 25, 30].map(function (n) { return [n, n ? n + '%' : 'Off']; });
  var EXTRAS = ['L4', 'R4', 'Left paddle', 'Right paddle'];
  /* the driver's button names, as printed on 8BitDo's Xbox-style controllers */
  var BUTTONS = [['a', 'A'], ['b', 'B'], ['x', 'X'], ['y', 'Y'], ['lb', 'LB'], ['rb', 'RB'], ['lt', 'LT'], ['rt', 'RT'],
    ['up', 'D-pad up'], ['down', 'D-pad down'], ['left', 'D-pad left'], ['right', 'D-pad right'],
    ['l3', 'Left stick click'], ['r3', 'Right stick click'], ['back', 'View'], ['start', 'Menu'], ['guide', 'Guide']];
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
      'grep -q "^status)" $d/8bitdo-start || { echo \'{"old":true}\'; exit 0; }; ' +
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

  function showStatus() {
    var a = info.driver.adapters, ready, i;
    for (i = 0; i < a.length; i++)
      if (a[i].state === 'xinput' || a[i].state === 'dinput') ready = a[i];
    $('art').className = ready && info.driver.running ? '' : 'off';
    if (!info.driver.running) status('warn', 'The driver is stopped');
    else if (ready) status('good', 'Controller connected');
    else if (!a.length) status('warn', 'Plug the adapter into the TV');
    else if (a[0].state === 'idle') status('warn', 'Turn the controller on');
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

  /* The name of a button on the emulated controller. */
  function targetName(t) {
    var own = LABELS[set.pad] || {};
    if (t === 'none') return 'Nothing';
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
    add(actionRow('Button layout', set.maps.length ? set.maps.length + (set.maps.length === 1 ? ' button' : ' buttons') + ' changed' :
      'Change what any button does, also L4, R4 and paddles.', function () { layout(0); }));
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

  function chooseApp(chosen, back) {
    var d = openDialog('Which app should open?', 'Loading the app list');
    d.back = back;
    exec("luna-send -n 1 luna://com.webos.applicationManager/listApps '{}'", function (err, out) {
      var apps = [];
      if (dialog !== d) return;         // closed in the meantime
      try {
        apps = JSON.parse(out).apps.filter(function (a) {
          return a.visible !== false && a.title && /^[\w.-]+$/.test(a.id);
        }).map(function (a) {
          return [a.id, a.title, a.id === APP_ID ? 'This app' : ''];
        });
      } catch (e) { /* reported below */ }
      if (!apps.length) { message('The app list could not be loaded', err ? err.text : ''); return; }
      apps.sort(function (a, b) { return a[1].toLowerCase() < b[1].toLowerCase() ? -1 : 1; });
      listDialog('Which app should open?', '', apps, 1, function (id, title) {
        store('title:' + id, title);
        chosen(id);
      }).back = back;
    });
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
    listDialog(name + ' acts as', '', list, 4, function (to) {
      if (m >= 0) set.maps.splice(m, 1);
      if (to !== 'reset') set.maps.push({ from: from, to: to });
      changed(at);
    }, Math.max(0, indexOf(list, now)), true).back = function () { layout(at); };
  }

  /* Wait until the driver reports a button that a standard controller does not have. */
  function learn(name, at) {
    var d, timer, end, start = null;
    d = openDialog('Press ' + name + ' now', 'Press and release it. The app waits a few seconds.');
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

  function notSeen(name, at) {
    var d = openDialog('The TV did not see ' + name,
      'Many 8BitDo controllers do not send their extra buttons in X-input mode. Two things can help: switch the controller to ' +
      'D-input mode, where some models do send them, or assign the button on the controller itself. The manual describes both.');
    buttons(d, [['Try again', function () { learn(name, at); }, true], ['Back', function () { layout(at); }]]);
    d.back = function () { layout(at); };
  }

  function diagnostics() {
    var d = openDialog('Diagnostics', '', true), log = el('div', 'log', 'Loading');
    d.box.appendChild(log);
    d.scroll = log;
    buttons(d, [['Close', closeDialog, true]]);
    exec('for d in ' + DIRS + '; do [ -x $d/8bitdo-driver ] && $d/8bitdo-driver probe; done; ' +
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
    var k = e.keyCode, back = k === 461 || k === 27, d = dialog, it, i;
    if (k < 37 && k !== 13 && !back) return;
    if (!back && k !== 13 && k > 40) return;
    e.preventDefault();
    if (back) {
      if (d) { if (d.back) d.back(); else closeDialog(); return; }
      if (saveTimer) { clearTimeout(saveTimer); commit(); }     // do not lose the last change
      if (window.PalmSystem && window.PalmSystem.platformBack) window.PalmSystem.platformBack();
      else window.close();
      return;
    }
    if (d) {
      i = d.focus;
      if (k === 13) { if (!e.repeat && d.items[i]) d.items[i].enter(); return; }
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
    if (k === 13 && it.enter && !e.repeat) it.enter();
  });
  $('panel').addEventListener('wheel', function (e) { scrollBy(e.deltaY > 0 ? 1 : -1); });

  function frame() {
    var list = navigator.getGamepads ? navigator.getGamepads() : [], pad = null, i;
    for (i = 0; i < list.length; i++)
      if (list[i] && list[i].mapping === 'standard' && !pad) pad = list[i];
    Controller.update($('art'), pad);
    if (!document.hidden) requestAnimationFrame(frame);
  }

  document.addEventListener('visibilitychange', function () {
    if (document.hidden) return;
    refresh();
    requestAnimationFrame(frame);
  });
  setInterval(function () { if (!document.hidden && !dialog && screen === 'settings') refresh(); }, 4000);

  drawPad();
  $('art').className = 'off';
  refresh();
  requestAnimationFrame(frame);
})();
