/* webOS 3 and 4 have browsers without CSS variables or grid. Only there, replace the style sheet by a
 * copy of it with plain colors (OLD_CSS, made from style.css when the app is built) and other boxes. */
(function () {
  'use strict';
  if (window.CSS && CSS.supports && CSS.supports('display', 'grid') && CSS.supports('color', 'var(--x)')) return;

  var BOXES = [
    'main, #pads, .list.grid, .test-body, .chips { display: flex; }',
    '#stage { width: 830px; flex: none; }',
    '#panel { flex: 1; min-width: 0; }',
    '.pad { flex: 1; margin-right: 16px; }',
    '.pad:last-child { margin-right: 0; }',
    '.list.grid, .chips { flex-wrap: wrap; align-content: flex-start; }',
    '.list.grid .item { width: 198px; margin: 0 14px 14px 0; }',
    '.list.grid .item:nth-child(4n) { margin-right: 0; }',
    '.box.wide .list.grid .item { width: 336px; }',
    '.test-body > :first-child { flex: 1; margin-right: 48px; }',
    '.test-body > :last-child { width: 640px; flex: none; }',
    '.chip { width: 315px; margin: 0 10px 10px 0; }',
    '.chip:nth-child(2n) { margin-right: 0; }'
  ].join('\n'), style = document.createElement('style');

  function colors(selector) {           // the variables set for it
    var found = {}, at = OLD_CSS.indexOf(selector + ' {');
    if (at < 0) return found;
    OLD_CSS.slice(at, OLD_CSS.indexOf('}', at)).replace(/--([\w-]+): ([^;]+);/g, function (all, name, value) { found[name] = value; });
    return found;
  }

  function apply() {
    var base = colors(':root'), own = colors('body[data-pad="' + document.body.getAttribute('data-pad') + '"]');
    style.textContent = OLD_CSS.replace(/var\(--([\w-]+)[^)]*\)/g, function (all, name) { return own[name] || base[name]; }) + BOXES;
  }

  document.head.appendChild(style);
  apply();
  new MutationObserver(apply).observe(document.body, { attributes: true, attributeFilter: ['data-pad'] });
})();
