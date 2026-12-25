(() => {
  'use strict';

  /* ==================== Catalog & Constants ==================== */
  const ARENA_MONSTERS = [
    { name: 'singularidad_fractal.pdf', label: 'Fractal', tag: '22 KB', desc: '11 nested Form XObjects · 48.8M rosettes · 29B Béziers' },
    { name: 'singularidad_gigapixel.pdf', label: 'Gigapixel', tag: '2.5 GB', desc: '46,341 × 46,341 px RGB image (> 2³¹ pixels)' },
    {
      name: 'singularidad_abismo.pdf', label: 'Abismo', tag: '99 MB',
      desc: '381 km x 381 km quadtree · /UserUnit 75000 · 0.1 mm detail',
      presets: [
        { label: 'Full 381 km', zoom: 1, cx: 0.5, cy: 0.5 },
        { label: 'Sector (80x)', zoom: 80, cx: 0.5, cy: 0.5 },
        { label: 'Micro (1500x)', zoom: 1500, cx: 0.5, cy: 0.5 }
      ]
    },
    { name: 'singularidad_malla.pdf', label: 'Malla', tag: '106 MB', desc: '36M triangles in two folded Gouraud mesh shadings (Hue mask)' },
    {
      name: 'singularidad_infinito.pdf', label: 'Infinito', tag: '319 MB',
      desc: '1,000,000 pages in degenerate tree · 1M outlines',
      presets: [
        { label: 'p. 1', page: 1 },
        { label: 'p. 982,335', page: 982335 },
        { label: 'p. 999,999', page: 999999 }
      ]
    },
    {
      name: 'singularidad_babel.pdf', label: 'Babel', tag: '53 KB',
      desc: '42-level nested tiling patterns · p. 2 is 10²⁰× zoom',
      presets: [
        { label: 'p. 1 (Overview)', page: 1 },
        { label: 'p. 2 (10²⁰× Zoom)', page: 2 }
      ]
    },
    { name: 'singularidad_oraculo.pdf', label: 'Oráculo', tag: '14 KB', desc: 'Per-pixel PostScript Mandelbrot · 410k operators' },
    { name: 'singularidad_guiones.pdf', label: 'Guiones', tag: '24 KB', desc: '999 lines · 10¹³ micro-dashes forming an image' },
    { name: 'singularidad_ovillo.pdf', label: 'Ovillo', tag: '8 MB', desc: '1,000,002-edge self-intersecting epicycloid needles' }
  ];

  const SAMPLE_DOCS = [
    {
      name: 'manual_ingenieria_1000p.pdf',
      label: 'Systems Manual (1,000 Pages)',
      tag: '1000P',
      desc: '1,000-page engineering manual · 20 chapters · zero-cache virtual scroll & scrubber',
      presets: [
        { label: 'p. 1', page: 1 },
        { label: 'p. 250', page: 250 },
        { label: 'p. 500', page: 500 },
        { label: 'p. 742', page: 742 },
        { label: 'p. 1,000', page: 1000 }
      ]
    },
    {
      name: 'plano_arquitectura_cad.pdf',
      label: 'Campus Master Plano (A0 CAD)',
      tag: 'A0 CAD',
      desc: '11.9 m x 8.4 m architectural & MEP blueprint · >250k vectors · 40x rebar detail',
      presets: [
        { label: 'Full A0', zoom: 1, cx: 0.5, cy: 0.5 },
        { label: 'Wing A Rebar (32x)', zoom: 32, cx: 0.245, cy: 0.28 },
        { label: 'Rotunda (10x)', zoom: 10, cx: 0.5, cy: 0.48 },
        { label: 'Wing B Bay (16x)', zoom: 16, cx: 0.70, cy: 0.28 },
        { label: 'Title Block (6x)', zoom: 6, cx: 0.875, cy: 0.89 }
      ]
    },
    {
      name: 'annual_report_2026.pdf',
      label: 'FY2026 Annual Report (12 Pages)',
      tag: 'Report',
      desc: 'Multi-column corporate report · KPI cards, vector bar charts & financial tables'
    },
    { name: 'philosophy_of_physics_sample.pdf', label: 'The Philosophy of Physics', tag: 'Sample', desc: 'Academic book · computation, chaos & pendulums' },
    { name: 'why_the_sky_is_blue_review.pdf', label: 'Why the sky is blue (Review)', tag: 'Sample', desc: 'Draft manuscript with reviewer sticky notes' }
  ];

  const MONSTER_MAP = new Map(ARENA_MONSTERS.map(m => [m.name, m]));
  const SAMPLE_MAP = new Map(SAMPLE_DOCS.map(s => [s.name, s]));
  const THEMES = ['light', 'sepia', 'dark', 'night'];
  const THEME_LABELS = { light: 'Studio Light', sepia: 'Warm Sepia', dark: 'Obsidian Dark', night: 'Night Invert' };

  const ANNOT_PALETTE = [
    { name: 'Yellow', hex: '#fde047', rgb: [0.99, 0.88, 0.28] },
    { name: 'Green', hex: '#86efac', rgb: [0.53, 0.94, 0.67] },
    { name: 'Blue', hex: '#93c5fd', rgb: [0.58, 0.77, 0.99] },
    { name: 'Pink', hex: '#fda4af', rgb: [0.99, 0.64, 0.69] }
  ];

  /* ==================== DOM Refs ==================== */
  const $ = id => document.getElementById(id);
  const el = {
    app: $('app'),
    dropOverlay: $('drop-overlay'),
    cmdBackdrop: $('cmd-backdrop'),
    cmdInput: $('cmd-input'),
    cmdResults: $('cmd-results'),
    sidebar: $('sidebar'),
    sidebarBackdrop: $('sidebar-backdrop'),
    btnSidebar: $('btn-sidebar'),
    btnCloseSidebar: $('btn-close-sidebar'),
    thumbsGrid: $('thumbs-grid'),
    docMetaCard: $('doc-meta-card'),
    outlinesList: $('outlines-list'),
    notesCountLabel: $('notes-count-label'),
    btnPaneAddNote: $('btn-pane-add-note'),
    notesList: $('notes-list'),
    libraryList: $('library-list'),
    inputUploadPdf: $('input-upload-pdf'),

    topbar: $('topbar'),
    btnDocSwitcher: $('btn-doc-switcher'),
    docBadge: $('doc-badge'),
    docTitle: $('doc-title'),
    btnPrevPage: $('btn-prev-page'),
    btnNextPage: $('btn-next-page'),
    pageJumpForm: $('page-jump-form'),
    inputPageNum: $('input-page-num'),
    labelPageTotal: $('label-page-total'),
    btnZoomOut: $('btn-zoom-out'),
    btnZoomReset: $('btn-zoom-reset'),
    btnZoomIn: $('btn-zoom-in'),
    btnViewMode: $('btn-view-mode'),
    btnFind: $('btn-find'),
    btnTheme: $('btn-theme'),
    btnZen: $('btn-zen'),
    btnExitZen: $('btn-exit-zen'),
    zenPageLabel: $('zen-page-label'),
    btnSmartToggle: $('btn-smart-toggle'),
    renderProgress: $('render-progress'),

    findBar: $('find-bar'),
    inputFind: $('input-find'),
    findStatus: $('find-status'),
    btnFindPrev: $('btn-find-prev'),
    btnFindNext: $('btn-find-next'),
    btnFindClose: $('btn-find-close'),
    findResultsList: $('find-results-list'),

    monsterBar: $('monster-bar'),
    modeBanner: $('mode-banner'),
    modeBannerText: $('mode-banner-text'),
    btnCancelMode: $('btn-cancel-mode'),

    stage: $('stage'),
    scrollContainer: $('scroll-container'),
    pagesStack: $('pages-stack'),
    singleContainer: $('single-container'),
    canvas: $('pdf-canvas'),
    singleTextLayer: $('single-text-layer'),
    singleSearchLayer: $('single-search-layer'),
    singleAnnotLayer: $('single-annot-layer'),
    cropPreviewBox: $('crop-preview-box'),
    dragRectBox: $('drag-rect-box'),
    scrubberRail: $('scrubber-rail'),
    scrubberTrack: $('scrubber-track'),
    scrubberThumb: $('scrubber-thumb'),
    scrubberBubble: $('scrubber-bubble'),
    scrubberPage: $('scrubber-page'),
    scrubberChapter: $('scrubber-chapter'),
    minimap: $('minimap'),
    minimapSheet: $('minimap-sheet'),
    minimapBody: $('minimap-body'),
    minimapImg: $('minimap-img'),
    minimapRect: $('minimap-rect'),
    btnMinimapFit: $('btn-minimap-fit'),
    btnMinimapToggle: $('btn-minimap-toggle'),
    hudZoom: $('hud-zoom'),
    hudRenderMs: $('hud-render-ms'),

    selPopover: $('selection-popover'),
    selBtnCopy: $('sel-btn-copy'),
    selBtnNote: $('sel-btn-note'),
    selBtnAsk: $('sel-btn-ask'),
    annotPopover: $('annot-popover'),

    mobPrev: $('mob-prev'),
    mobNext: $('mob-next'),
    mobPagePill: $('mob-page-pill'),
    mobZoom: $('mob-zoom'),
    mobTheme: $('mob-theme'),
    mobNote: $('mob-note'),

    smartPanel: $('smart-panel'),
    smartResizer: $('smart-resizer'),
    smartSheetHandle: $('smart-sheet-handle'),
    smartTitle: $('smart-title'),
    smartStatusPill: $('smart-status-pill'),
    btnSmartClear: $('btn-smart-clear'),
    btnSmartSettings: $('btn-smart-settings'),
    btnSmartClose: $('btn-smart-close'),
    smartSettingsDrawer: $('smart-settings-drawer'),
    chkByok: $('chk-byok-enabled'),
    byokFields: $('byok-fields'),
    inputByokUrl: $('input-byok-url'),
    inputByokModel: $('input-byok-model'),
    inputByokKey: $('input-byok-key'),
    returnPosBar: $('return-pos-bar'),
    btnReturnPos: $('btn-return-pos'),
    returnPosLabel: $('return-pos-label'),
    smartBody: $('smart-body'),
    smartEmpty: $('smart-empty'),
    smartContextSub: $('smart-context-sub'),
    smartMessages: $('smart-messages'),
    smartContextBar: $('smart-context-bar'),
    smartContextText: $('smart-context-text'),
    btnClearContext: $('btn-clear-context'),
    smartForm: $('smart-form'),
    btnRegionCrop: $('btn-region-crop'),
    inputSmartAsk: $('input-smart-ask'),
    btnSmartSend: $('btn-smart-send'),
    iconSendArrow: $('icon-send-arrow'),
    iconSendStop: $('icon-send-stop'),

    toastContainer: $('toast-container')
  };

  const ctx = el.canvas.getContext('2d', { alpha: false });

  /* ==================== State ==================== */
  const state = {
    files: [],
    currentFile: null,
    pageCount: 1,
    currentPage: 0, // 0-indexed
    pagesSample: [],
    outlines: [],
    pageMetaCache: new Map(), // page0 -> { width, height }
    textCache: new Map(),     // page0 -> spans[]
    annotCache: new Map(),    // page0 -> annots[]
    bitmapCache: new Map(),   // key -> { img, w, h }
    tileCache: new Map(),     // single-page viewport tile LRU

    viewMode: 'scroll',       // 'scroll' | 'single'
    tool: 'select',           // 'select' | 'pan' | 'highlight' | 'note' | 'crop'
    theme: localStorage.getItem('bestpdf_theme') || 'light',
    sidebarOpen: window.innerWidth >= 1160,
    sidebarTab: 'thumbs',
    zenMode: false,

    // Scroll mode zoom (1.0 = fit width/comfort)
    scrollZoom: 1.0,
    scrollFit: 'page', // 'page' | 'width' | 'custom'
    scrollObserver: null,
    scrollCards: new Map(), // page0 -> { card, canvas, textLayer, searchLayer, annotLayer, renderedKey }

    // Single-page / Deep-zoom camera
    vpW: 800,
    vpH: 600,
    dpr: Math.min(window.devicePixelRatio || 1, 2.0),
    bitmapCacheBytes: 0,
    zoom: 1.0,
    fitMode: 'page',
    panX: 0,
    panY: 0,
    activeTile: null,
    singleBaseBitmap: null, // pinned { file, page0, img, w, h } so zooming out NEVER flashes white
    tileDebounce: null,
    tileAbort: null,
    renderRaf: null,
    inFlightCount: 0,

    // Search
    findQuery: '',
    findHits: [],
    findIdx: -1,
    findTimer: null,

    // Selection / Annotations
    pendingSelection: null, // { page0, text, rect: { x0, y0, x1, y1 } }
    dragState: null,

    // Smart AI
    smartOpen: false,
    smartBusy: false,
    smartAbort: null,
    smartHistory: [],
    smartContext: null, // { type: 'region'|'text', page0, text?, region? }
    returnPage0: null,

    // Command Palette
    cmdOpen: false,
    cmdItems: [],
    cmdActiveIdx: 0
  };

  /* ==================== Utilities ==================== */
  const clamp = (v, lo, hi) => Math.max(lo, Math.min(hi, v));
  const isMobile = () => window.innerWidth <= 768;
  const isCompactSidebar = () => window.innerWidth <= 1080;
  const fmtNum = n => Number(n).toLocaleString('en-US');
  const baseName = p => (!p ? '' : p.slice(p.lastIndexOf('/') + 1));

  function escHtml(s) {
    return String(s).replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;').replace(/"/g, '&quot;');
  }

  function rgbToCss(color, alpha) {
    if (Array.isArray(color) && color.length >= 3) {
      const r = Math.round(clamp(color[0], 0, 1) * 255);
      const g = Math.round(clamp(color[1], 0, 1) * 255);
      const b = Math.round(clamp(color[2], 0, 1) * 255);
      return alpha !== undefined ? `rgba(${r},${g},${b},${alpha})` : `rgb(${r},${g},${b})`;
    }
    if (typeof color === 'string' && color.startsWith('#')) {
      if (alpha === undefined) return color;
      const n = parseInt(color.slice(1), 16);
      return `rgba(${(n >> 16) & 255},${(n >> 8) & 255},${n & 255},${alpha})`;
    }
    return alpha !== undefined ? `rgba(253,224,71,${alpha})` : '#fde047';
  }

  function hexToRgb01(hex) {
    const n = parseInt(hex.replace('#', ''), 16);
    return [((n >> 16) & 255) / 255, ((n >> 8) & 255) / 255, (n & 255) / 255];
  }

  function toast(msg) {
    const node = document.createElement('div');
    node.className = 'toast';
    node.textContent = msg;
    el.toastContainer.appendChild(node);
    setTimeout(() => {
      node.style.opacity = '0';
      node.style.transition = 'opacity 0.2s';
      setTimeout(() => node.remove(), 220);
    }, 2200);
  }

  function setLoading(delta) {
    state.inFlightCount = Math.max(0, state.inFlightCount + delta);
    el.renderProgress.classList.toggle('loading', state.inFlightCount > 0);
  }

  const isLowRam = () => isMobile() || (navigator.deviceMemory && navigator.deviceMemory <= 4) || (navigator.hardwareConcurrency && navigator.hardwareConcurrency <= 4);
  const getEffectiveDpr = () => {
    const raw = window.devicePixelRatio || 1;
    return isLowRam() ? Math.min(raw, 1.5) : Math.min(raw, 2.0);
  };
  const getMaxTileDim = () => (isLowRam() ? 1400 : 2048);
  const getBitmapCacheBudget = () => (isLowRam() ? 4 * 1024 * 1024 : 8 * 1024 * 1024);
  const getMaxLiveScrollCanvases = () => (isLowRam() ? 4 : 6);

  function clearSingleBaseBitmap() {
    if (state.singleBaseBitmap && state.singleBaseBitmap.img && typeof state.singleBaseBitmap.img.close === 'function') {
      try { state.singleBaseBitmap.img.close(); } catch (_) {}
    }
    state.singleBaseBitmap = null;
  }

  function clearBitmapCache() {
    const pinnedImg = state.singleBaseBitmap ? state.singleBaseBitmap.img : null;
    for (const entry of state.bitmapCache.values()) {
      if (entry && entry.img && entry.img !== pinnedImg && typeof entry.img.close === 'function') {
        try { entry.img.close(); } catch (_) {}
      }
    }
    state.bitmapCache.clear();
    state.bitmapCacheBytes = 0;
    clearSingleBaseBitmap();
  }

  function putBitmapCache(key, entry) {
    const budget = getBitmapCacheBudget();
    const pinnedImg = state.singleBaseBitmap ? state.singleBaseBitmap.img : null;
    const activeImg = state.activeTile ? state.activeTile.img : null;
    const entryBytes = Math.max(4096, Math.round((entry.w || 512) * (entry.h || 512) * 4));
    if (state.bitmapCache.has(key)) {
      const prev = state.bitmapCache.get(key);
      state.bitmapCacheBytes = Math.max(0, (state.bitmapCacheBytes || 0) - (prev.bytes || 0));
      state.bitmapCache.delete(key);
    }
    entry.bytes = entryBytes;
    state.bitmapCache.set(key, entry);
    state.bitmapCacheBytes = (state.bitmapCacheBytes || 0) + entryBytes;
    while (state.bitmapCache.size > 2 && state.bitmapCacheBytes > budget) {
      const oldKey = state.bitmapCache.keys().next().value;
      const old = state.bitmapCache.get(oldKey);
      state.bitmapCacheBytes = Math.max(0, state.bitmapCacheBytes - (old.bytes || 0));
      if (old && old.img && old.img !== pinnedImg && old.img !== activeImg && typeof old.img.close === 'function') {
        try { old.img.close(); } catch (_) {}
      }
      state.bitmapCache.delete(oldKey);
    }
  }

  function setLru(map, key, value, limit) {
    if (map.has(key)) map.delete(key);
    map.set(key, value);
    while (map.size > limit) {
      const k = map.keys().next().value;
      const old = map.get(k);
      if (old && old.img && typeof old.img.close === 'function') {
        try { old.img.close(); } catch (_) {}
      }
      map.delete(k);
    }
  }

  async function blobToDrawable(blob) {
    if (typeof createImageBitmap === 'function') {
      try { return await createImageBitmap(blob); } catch (_) {}
    }
    return new Promise((resolve, reject) => {
      const url = URL.createObjectURL(blob);
      const img = new Image();
      img.onload = () => { URL.revokeObjectURL(url); resolve(img); };
      img.onerror = err => { URL.revokeObjectURL(url); reject(err); };
      img.src = url;
    });
  }

  function friendlyDocInfo(fileId) {
    const bn = baseName(fileId);
    const m = MONSTER_MAP.get(bn);
    if (m) return { label: m.label, badge: 'ARENA', badgeClass: '', desc: m.desc, presets: m.presets || null };
    const s = SAMPLE_MAP.get(bn);
    if (s) return { label: s.label, badge: s.tag === 'A0 CAD' ? 'CAD' : 'SAMPLE', badgeClass: 'sample', desc: s.desc, presets: s.presets || null };
    return { label: bn.replace(/\.pdf$/i, ''), badge: 'PDF', badgeClass: 'sample', desc: fileId, presets: null };
  }

  /* ==================== Theme & Chrome State ==================== */
  function applyTheme(t) {
    if (!THEMES.includes(t)) t = 'light';
    state.theme = t;
    document.documentElement.setAttribute('data-theme', t);
    localStorage.setItem('bestpdf_theme', t);
  }

  function cycleTheme() {
    const idx = (THEMES.indexOf(state.theme) + 1) % THEMES.length;
    applyTheme(THEMES[idx]);
    toast(`Theme: ${THEME_LABELS[state.theme]}`);
  }

  function setSidebarOpen(open) {
    state.sidebarOpen = !!open;
    el.sidebar.classList.toggle('collapsed', !state.sidebarOpen);
    el.btnSidebar.classList.toggle('active', state.sidebarOpen);
    el.sidebarBackdrop.classList.toggle('hidden', !state.sidebarOpen || !isCompactSidebar());
    setTimeout(() => {
      if (state.viewMode === 'single') resizeSingleCanvas();
      else layoutScrollPages();
    }, 230);
  }

  function setSidebarTab(tab) {
    state.sidebarTab = tab;
    document.querySelectorAll('.sidebar-tab').forEach(btn => {
      const act = btn.dataset.tab === tab;
      btn.classList.toggle('active', act);
      btn.setAttribute('aria-selected', String(act));
    });
    ['thumbs', 'outlines', 'notes', 'library'].forEach(t => {
      const pane = $(`pane-${t}`);
      if (pane) pane.classList.toggle('active', t === tab);
    });
    if (tab === 'thumbs') renderThumbnails();
    if (tab === 'notes') renderNotesPane();
  }

  function setTool(tool) {
    state.tool = tool;
    el.stage.classList.remove('tool-select', 'tool-pan', 'tool-highlight', 'tool-note', 'tool-crop');
    el.stage.classList.add(`tool-${tool}`);
    document.querySelectorAll('.tool-seg').forEach(b => {
      b.classList.toggle('active', b.dataset.tool === tool);
    });
    el.btnRegionCrop.classList.toggle('active', tool === 'crop');

    if (tool === 'crop') {
      el.modeBannerText.textContent = 'Drag over any region of the PDF to attach as Smart context';
      el.modeBanner.classList.remove('hidden');
    } else if (tool === 'highlight') {
      el.modeBannerText.textContent = 'Drag a box on the page to highlight';
      el.modeBanner.classList.remove('hidden');
    } else if (tool === 'note') {
      el.modeBannerText.textContent = 'Click anywhere on the page to place a sticky note';
      el.modeBanner.classList.remove('hidden');
    } else {
      el.modeBanner.classList.add('hidden');
    }
    hideSelectionPopover();
  }

  function setZenMode(on) {
    state.zenMode = !!on;
    el.app.classList.toggle('zen-mode', state.zenMode);
    el.btnExitZen.classList.toggle('hidden', !state.zenMode);
    if (state.zenMode && state.sidebarOpen) setSidebarOpen(false);
    setTimeout(() => {
      if (state.viewMode === 'single') resizeSingleCanvas();
      else layoutScrollPages();
    }, 60);
  }

  function setSmartOpen(open) {
    state.smartOpen = !!open;
    if (state.smartOpen && window.innerWidth < 1440 && state.sidebarOpen) {
      setSidebarOpen(false);
    }
    el.smartPanel.classList.toggle('hidden', !state.smartOpen);
    el.app.classList.toggle('smart-open', state.smartOpen);
    el.btnSmartToggle.classList.toggle('active', state.smartOpen);
    if (state.smartOpen) {
      updateSmartEmptyContext();
      setTimeout(() => el.inputSmartAsk.focus(), 60);
    }
    setTimeout(() => {
      if (state.viewMode === 'single') resizeSingleCanvas();
      else layoutScrollPages();
    }, 60);
  }

  function updatePageUi() {
    const p1 = state.currentPage + 1;
    el.inputPageNum.value = String(p1);
    el.labelPageTotal.textContent = `/ ${fmtNum(state.pageCount)}`;
    el.mobPagePill.textContent = `${fmtNum(p1)} / ${fmtNum(state.pageCount)}`;
    el.zenPageLabel.textContent = `Page ${fmtNum(p1)} / ${fmtNum(state.pageCount)}`;
    el.btnPrevPage.disabled = state.currentPage <= 0;
    el.btnNextPage.disabled = state.currentPage >= state.pageCount - 1;
    el.mobPrev.disabled = state.currentPage <= 0;
    el.mobNext.disabled = state.currentPage >= state.pageCount - 1;

    // Highlight active thumb & outline
    el.thumbsGrid.querySelectorAll('.thumb-card').forEach(c => {
      c.classList.toggle('active', Number(c.dataset.page) === state.currentPage);
    });
    updateActiveOutline();
    updateMonsterBarActive();
    updateScrubberUi();
    updateSmartEmptyContext();
    if (state.sidebarTab === 'notes') renderNotesPane();
  }

  function findChapterForPage(page0) {
    if (!state.outlines || !state.outlines.length) return '';
    let best = '';
    for (const o of state.outlines) {
      const op = Number(o.page ?? o.page_idx ?? -1);
      if (op >= 0 && op <= page0 && o.title) best = o.title;
    }
    return best;
  }

  function updateScrubberUi(overridePage0 = null) {
    if (!el.scrubberRail) return;
    const show = state.pageCount >= 15;
    el.scrubberRail.classList.toggle('hidden', !show);
    if (!show) return;
    const p = overridePage0 !== null ? clamp(overridePage0, 0, state.pageCount - 1) : state.currentPage;
    const frac = state.pageCount > 1 ? p / (state.pageCount - 1) : 0;
    const pct = `${(frac * 100).toFixed(3)}%`;
    el.scrubberThumb.style.top = pct;
    el.scrubberBubble.style.top = pct;
    el.scrubberPage.textContent = `Page ${fmtNum(p + 1)} / ${fmtNum(state.pageCount)}`;
    el.scrubberChapter.textContent = findChapterForPage(p);
  }

  function updateZoomUi() {
    const z = state.viewMode === 'scroll' ? state.scrollZoom : state.zoom;
    const pct = z >= 100 ? `${Math.round(z)}×` : `${Math.round(z * 100)}%`;
    el.btnZoomReset.textContent = pct;
    el.mobZoom.textContent = state.viewMode === 'scroll'
      ? (state.scrollFit === 'width' ? 'Width' : pct)
      : (state.fitMode === 'width' ? 'Width' : pct);
    if (z > 1.05) {
      el.hudZoom.textContent = pct;
      el.hudZoom.classList.remove('hidden');
    } else {
      el.hudZoom.classList.add('hidden');
    }
  }

  function updateRenderLatency(ms, cacheHit) {
    if (ms === null || ms === undefined || Number.isNaN(ms)) return;
    if (cacheHit && ms < 0.05) {
      el.hudRenderMs.textContent = 'cached';
    } else {
      el.hudRenderMs.textContent = `${ms < 10 ? ms.toFixed(1) : Math.round(ms)} ms`;
    }
  }

  /* ==================== API Layer ==================== */
  async function apiJson(url, opts) {
    const res = await fetch(url, opts);
    if (!res.ok) {
      let msg = `${res.status} ${res.statusText}`;
      try {
        const j = await res.json();
        if (j && j.error) msg = j.error;
      } catch (_) {}
      throw new Error(msg);
    }
    return res.json();
  }

  function normalizePageMeta(s) {
    if (!s) return { width: 612, height: 792, userUnit: 1, rotate: 0 };
    const rawW = Number(s.width) || Math.abs((Number(s.x1) || 612) - (Number(s.x0) || 0)) || 612;
    const rawH = Number(s.height) || Math.abs((Number(s.y1) || 792) - (Number(s.y0) || 0)) || 792;
    const rot = ((Number(s.rotate || 0) % 360) + 360) % 360;
    const width = (rot === 90 || rot === 270) ? rawH : rawW;
    const height = (rot === 90 || rot === 270) ? rawW : rawH;
    const userUnit = Number(s.userUnit || s.user_unit || 1) || 1;
    return { width, height, userUnit, rotate: rot };
  }

  async function fetchPageMeta(page0) {
    if (state.pageMetaCache.has(page0)) return state.pageMetaCache.get(page0);
    if (page0 < state.pagesSample.length && state.pagesSample[page0]) {
      const meta = normalizePageMeta(state.pagesSample[page0]);
      state.pageMetaCache.set(page0, meta);
      return meta;
    }
    const info = await apiJson(`/api/doc/page_info?file=${encodeURIComponent(state.currentFile)}&page=${page0}`);
    const meta = normalizePageMeta(info);
    state.pageMetaCache.set(page0, meta);
    return meta;
  }

  async function fetchTileBitmap(page0, w, h, viewport, signal, skipCache = false) {
    const qs = new URLSearchParams({
      file: state.currentFile,
      page: String(page0),
      w: String(Math.round(w)),
      h: String(Math.round(h))
    });
    if (viewport) {
      qs.set('vx0', viewport.vx0.toFixed(7));
      qs.set('vy0', viewport.vy0.toFixed(7));
      qs.set('vx1', viewport.vx1.toFixed(7));
      qs.set('vy1', viewport.vy1.toFixed(7));
    }
    const key = qs.toString();
    if (!skipCache) {
      const cached = state.bitmapCache.get(key);
      if (cached) {
        putBitmapCache(key, cached);
        return { img: cached.img, renderMs: 0, hit: true };
      }
    }
    setLoading(1);
    try {
      const res = await fetch(`/api/doc/tile?${key}`, { signal });
      if (!res.ok) throw new Error(`Tile HTTP ${res.status}`);
      const ms = parseFloat(res.headers.get('X-Render-Ms') || '0');
      const hit = res.headers.get('X-Cache') === 'HIT';
      const blob = await res.blob();
      const img = await blobToDrawable(blob);
      if (!skipCache) {
        putBitmapCache(key, { img, w: Math.round(w), h: Math.round(h) });
      }
      return { img, renderMs: ms, hit };
    } finally {
      setLoading(-1);
    }
  }

  async function fetchPageText(page0) {
    if (state.textCache.has(page0)) return state.textCache.get(page0);
    if (state.pageCount > 10000) return [];
    try {
      const spans = await apiJson(`/api/doc/text?file=${encodeURIComponent(state.currentFile)}&page=${page0}`);
      const list = Array.isArray(spans) ? spans : [];
      setLru(state.textCache, page0, list, 12);
      return list;
    } catch (_) {
      return [];
    }
  }

  async function fetchPageAnnotations(page0, force = false) {
    if (!force && state.annotCache.has(page0)) return state.annotCache.get(page0);
    try {
      const data = await apiJson(`/api/doc/annotations?file=${encodeURIComponent(state.currentFile)}&page=${page0}`);
      const list = Array.isArray(data.annotations) ? data.annotations : [];
      setLru(state.annotCache, page0, list, 16);
      return list;
    } catch (_) {
      return [];
    }
  }

  /* ==================== Document Loading & Library ==================== */
  async function loadFileList() {
    try {
      const data = await apiJson('/api/files');
      state.files = Array.isArray(data.files) ? data.files : [];
      renderLibraryPane();
    } catch (err) {
      toast(`Failed to load files: ${err.message}`);
    }
  }

  async function openDocument(fileId, targetPage0 = 0) {
    if (!fileId) return;
    hideAnnotPopover();
    hideSelectionPopover();
    if (state.tileAbort) { try { state.tileAbort.abort(); } catch (_) {} }

    state.currentFile = fileId;
    state.currentPage = Math.max(0, targetPage0);
    state.pageMetaCache.clear();
    state.textCache.clear();
    state.annotCache.clear();
    clearBitmapCache();
    state.activeTile = null;
    state.findHits = [];
    state.findIdx = -1;
    state.smartContext = null;
    state.returnPage0 = null;
    updateSmartContextBar();
    updateReturnPosBar();

    const info = friendlyDocInfo(fileId);
    el.docTitle.textContent = info.label;
    el.docBadge.textContent = info.badge;
    el.docBadge.className = `doc-badge ${info.badgeClass}`;
    el.docBadge.classList.remove('hidden');
    document.title = `${info.label} - BestPDF`;

    setLoading(1);
    try {
      const meta = await apiJson(`/api/doc/info?file=${encodeURIComponent(fileId)}`);
      state.pageCount = Math.max(1, Number(meta.pageCount || meta.page_count || 1));
      state.pagesSample = Array.isArray(meta.pages_sample) ? meta.pages_sample : [];
      state.outlines = Array.isArray(meta.outlines) ? meta.outlines : [];
      state.currentPage = clamp(targetPage0, 0, state.pageCount - 1);

      // Use continuous virtual scroll up to 2,500 pages; single-page deep-zoom for massive CAD sheets or 1M-page docs
      const bn = baseName(fileId);
      const p0 = state.pagesSample[0] ? normalizePageMeta(state.pagesSample[0]) : null;
      const isLargeSheet = !!(p0 && (Math.max(p0.width, p0.height) >= 1200 || p0.userUnit > 1.01));
      const preferSingle = state.pageCount > 2500 || isLargeSheet || bn === 'plano_arquitectura_cad.pdf' || bn === 'singularidad_abismo.pdf' || bn === 'singularidad_babel.pdf';
      state.viewMode = preferSingle ? 'single' : 'scroll';
      state.scrollZoom = 1.0;
      state.scrollFit = isMobile() ? 'width' : 'page';
      state.zoom = 1.0;
      state.fitMode = isMobile() ? 'width' : 'page';
      state.panX = 0;
      state.panY = 0;

      renderDocMeta(meta);
      renderOutlines();
      renderMonsterBar();
      renderLibraryPane();
      applyViewMode();
      updatePageUi();
      updateZoomUi();
      // Avoid firing a redundant thumbnail render on 1-page massive blueprints/posters
      if (state.pageCount === 1 && state.sidebarTab === 'thumbs') {
        setSidebarOpen(false);
      } else if (state.sidebarTab === 'thumbs') {
        renderThumbnails();
      }
      if (state.sidebarTab === 'notes') renderNotesPane();

      if (state.viewMode === 'scroll') {
        buildScrollPages();
        scrollToPage(state.currentPage, false);
      } else {
        await goToSinglePage(state.currentPage);
      }
      if (meta.openMs !== undefined) {
        el.hudRenderMs.textContent = `open ${meta.openMs < 1 ? '<1' : Math.round(meta.openMs)} ms`;
      }
    } catch (err) {
      toast(`Could not open PDF: ${err.message}`);
    } finally {
      setLoading(-1);
    }
  }

  function applyViewMode() {
    const isScroll = state.viewMode === 'scroll';
    el.scrollContainer.classList.toggle('hidden', !isScroll);
    el.singleContainer.classList.toggle('hidden', isScroll);
    el.btnViewMode.classList.toggle('active', isScroll);
    el.btnViewMode.title = isScroll ? 'Continuous Scroll (click for Single Page)' : 'Single Page / Deep Zoom (click for Continuous Scroll)';
    if (!isScroll) resizeSingleCanvas();
    updateMinimap();
  }

  /* ==================== Continuous Scroll Mode ==================== */
  function computeScrollPageSize(meta) {
    const padX = isMobile() ? 20 : 64;
    const padY = isMobile() ? 28 : 56;
    const availW = Math.max(160, el.scrollContainer.clientWidth - padX);
    const availH = Math.max(200, el.scrollContainer.clientHeight - padY);
    const aspect = (meta.width || 612) / Math.max(1, meta.height || 792);

    let w, h;
    if (state.scrollFit === 'width' || isMobile()) {
      w = Math.min(availW, isMobile() ? availW : 920);
      h = w / aspect;
    } else {
      h = Math.min(availH, 1020);
      w = h * aspect;
      if (w > availW) {
        w = availW;
        h = w / aspect;
      }
    }
    return { width: Math.round(w * state.scrollZoom), height: Math.round(h * state.scrollZoom) };
  }

  function releaseScrollPageResources(item) {
    if (!item) return;
    if (item.abortCtrl) {
      try { item.abortCtrl.abort(); } catch (_) {}
      item.abortCtrl = null;
    }
    if (item.canvas) {
      item.canvas.width = 0;
      item.canvas.height = 0;
      item.canvas.remove();
      item.canvas = null;
    }
    if (item.textLayer) item.textLayer.innerHTML = '';
    if (item.annotLayer) item.annotLayer.innerHTML = '';
    item.renderedKey = null;
    item.renderedW = 0;
    item.renderedH = 0;
    item.textLoaded = false;
  }

  function evictDistantScrollPages(anchorPage0) {
    const maxLive = getMaxLiveScrollCanvases();
    const keepRadius = Math.max(1, Math.floor((maxLive - 1) / 2));
    const live = [];
    state.scrollCards.forEach((item, p) => {
      if (item.canvas || item.abortCtrl || item.textLoaded) {
        const dist = Math.abs(p - anchorPage0);
        if (dist > keepRadius) {
          releaseScrollPageResources(item);
        } else {
          live.push({ p, dist, item });
        }
      }
    });
    if (live.length > maxLive) {
      live.sort((a, b) => b.dist - a.dist);
      for (let i = 0; i < live.length - maxLive; i++) {
        releaseScrollPageResources(live[i].item);
      }
    }
  }

  function buildScrollPages() {
    if (state.scrollObserver) state.scrollObserver.disconnect();
    state.scrollCards.forEach(item => releaseScrollPageResources(item));
    state.scrollCards.clear();
    el.pagesStack.innerHTML = '';

    const defaultMeta = state.pagesSample[0]
      ? normalizePageMeta(state.pagesSample[0])
      : { width: 612, height: 792, userUnit: 1, rotate: 0 };

    const frag = document.createDocumentFragment();
    for (let p = 0; p < state.pageCount; p++) {
      const meta = state.pagesSample[p] ? normalizePageMeta(state.pagesSample[p]) : defaultMeta;
      if (p < 128) state.pageMetaCache.set(p, meta);
      const sz = computeScrollPageSize(meta);

      const card = document.createElement('div');
      card.className = 'page-card';
      card.dataset.page = String(p);
      card.style.width = `${sz.width}px`;
      card.style.height = `${sz.height}px`;

      // Lightweight shell: canvas is mounted lazily only while in the active viewport window!
      const textLayer = document.createElement('div');
      textLayer.className = 'text-layer';
      const searchLayer = document.createElement('div');
      searchLayer.className = 'overlay-bucket';
      const annotLayer = document.createElement('div');
      annotLayer.className = 'overlay-bucket';

      card.append(textLayer, searchLayer, annotLayer);
      wirePageCardInteractions(card, p);
      frag.appendChild(card);

      state.scrollCards.set(p, {
        card,
        canvas: null,
        textLayer,
        searchLayer,
        annotLayer,
        renderedKey: null,
        renderedW: 0,
        renderedH: 0,
        textLoaded: false,
        abortCtrl: null
      });
    }
    el.pagesStack.appendChild(frag);

    state.scrollObserver = new IntersectionObserver(entries => {
      for (const entry of entries) {
        const p = Number(entry.target.dataset.page);
        if (entry.isIntersecting) {
          renderScrollPage(p);
        } else {
          const item = state.scrollCards.get(p);
          if (item && Math.abs(p - state.currentPage) > 2) {
            releaseScrollPageResources(item);
          }
        }
      }
    }, { root: el.scrollContainer, rootMargin: '320px 0px' });

    state.scrollCards.forEach(item => state.scrollObserver.observe(item.card));
  }

  let scrollZoomTimer = 0;

  function layoutScrollPages() {
    if (state.viewMode !== 'scroll') return;
    const defaultMeta = state.pagesSample[0]
      ? normalizePageMeta(state.pagesSample[0])
      : { width: 612, height: 792, userUnit: 1, rotate: 0 };
    state.scrollCards.forEach((item, p) => {
      const meta = state.pageMetaCache.get(p) || defaultMeta;
      const sz = computeScrollPageSize(meta);
      item.card.style.width = `${sz.width}px`;
      item.card.style.height = `${sz.height}px`;
      // NEVER delete visible canvases on zoom! CSS stretches the existing canvas at 60 FPS with 0 flash.
    });
    // Debounce crisp re-render so rapid zoom wheel/pinch fires 0 intermediate tile storms!
    clearTimeout(scrollZoomTimer);
    scrollZoomTimer = setTimeout(() => {
      if (state.viewMode !== 'scroll') return;
      const cRect = el.scrollContainer.getBoundingClientRect();
      const lo = Math.max(0, state.currentPage - 2);
      const hi = Math.min(state.pageCount - 1, state.currentPage + 2);
      for (let p = lo; p <= hi; p++) {
        const it = state.scrollCards.get(p);
        if (!it) continue;
        const r = it.card.getBoundingClientRect();
        if (r.bottom >= cRect.top - 240 && r.top <= cRect.bottom + 240) {
          renderScrollPage(p);
          // Re-sync text/annot overlay sizes to new card dimensions without flashing canvas
          const cssW = Math.max(100, it.card.clientWidth);
          const cssH = Math.max(100, it.card.clientHeight);
          const spans = state.textCache.get(p);
          if (spans && it.canvas) populateTextLayer(it.textLayer, spans, cssW, cssH, p);
          const annots = state.annotCache.get(p);
          if (annots && it.canvas) renderPageAnnotsInto(it.annotLayer, annots, p, cssW, cssH);
          renderPageSearchHitsInto(it.searchLayer, p, cssW, cssH);
        }
      }
    }, 110);
  }

  async function renderScrollPage(page0) {
    const item = state.scrollCards.get(page0);
    if (!item) return;
    const cssW = Math.max(100, item.card.clientWidth);
    const cssH = Math.max(100, item.card.clientHeight);
    const dpr = getEffectiveDpr();
    const maxDim = getMaxTileDim();
    // Quantize width to 128px steps so tiny zoom tweaks never trigger redundant renders
    const rawW = Math.min(maxDim, Math.round(cssW * dpr));
    const reqW = Math.min(maxDim, Math.max(256, Math.ceil(rawW / 128) * 128));
    const reqH = Math.min(Math.round(maxDim * 1.4), Math.max(256, Math.round(reqW * (cssH / cssW))));
    const key = `${state.currentFile}|${page0}|${reqW}x${reqH}`;

    // If canvas is already drawn at equal or higher resolution (e.g. zooming OUT), reuse it in 0 ms!
    if (item.canvas && item.renderedW >= reqW * 0.92 && item.renderedW <= reqW * 2.2) {
      return;
    }
    if (item.renderedKey === key && item.canvas) return;

    if (item.abortCtrl) { try { item.abortCtrl.abort(); } catch (_) {} }
    const ac = new AbortController();
    item.abortCtrl = ac;
    const pendingKey = key;

    try {
      // Keep existing canvas visible & stretched while sharper tile arrives -> ZERO white flash!
      const { img, renderMs, hit } = await fetchTileBitmap(page0, reqW, reqH, null, ac.signal, true);
      if (ac.signal.aborted) {
        if (img && typeof img.close === 'function') { try { img.close(); } catch (_) {} }
        return;
      }
      if (!item.canvas) {
        const cv = document.createElement('canvas');
        item.card.prepend(cv);
        item.canvas = cv;
      }
      item.canvas.width = reqW;
      item.canvas.height = reqH;
      const c2 = item.canvas.getContext('2d', { alpha: false });
      c2.fillStyle = '#ffffff';
      c2.fillRect(0, 0, reqW, reqH);
      c2.drawImage(img, 0, 0, reqW, reqH);
      if (img && typeof img.close === 'function') { try { img.close(); } catch (_) {} }
      item.renderedKey = pendingKey;
      item.renderedW = reqW;
      item.renderedH = reqH;
      item.abortCtrl = null;
      if (page0 === state.currentPage) updateRenderLatency(renderMs, hit);
      evictDistantScrollPages(state.currentPage);
    } catch (_) {
      if (item.abortCtrl === ac) item.abortCtrl = null;
      return;
    }

    // Populate interactive selectable text layer & overlays lazily
    if (!item.textLoaded && item.canvas) {
      item.textLoaded = true;
      fetchPageText(page0).then(spans => {
        if (item.canvas) populateTextLayer(item.textLayer, spans, cssW, cssH, page0);
      });
    }
    if (item.canvas) {
      fetchPageAnnotations(page0).then(annots => {
        if (item.canvas) renderPageAnnotsInto(item.annotLayer, annots, page0, cssW, cssH);
      });
      renderPageSearchHitsInto(item.searchLayer, page0, cssW, cssH);
    }
  }

  function prefetchPage() {
    // Disabled: native C11 renders in ~3-8 ms so speculative prefetch only wastes mobile RAM.
  }

  function scrollToPage(page0, smooth = true, pulse = false) {
    const p = clamp(page0, 0, state.pageCount - 1);
    const jumpDist = Math.abs(p - state.currentPage);
    state.currentPage = p;
    updatePageUi();
    evictDistantScrollPages(p);
    const item = state.scrollCards.get(p);
    if (!item) return;
    const top = item.card.offsetTop - 20;
    const useSmooth = smooth && jumpDist <= 3;
    el.scrollContainer.scrollTo({ top: Math.max(0, top), behavior: useSmooth ? 'smooth' : 'auto' });
    renderScrollPage(p);
    if (pulse) {
      item.card.classList.remove('pulse-highlight');
      void item.card.offsetWidth;
      item.card.classList.add('pulse-highlight');
    }
  }

  function handleScrollTrack() {
    if (state.viewMode !== 'scroll' || !state.scrollCards.size) return;
    const viewMid = el.scrollContainer.scrollTop + el.scrollContainer.clientHeight * 0.35;
    // O(log N) binary search across 1,000+ pages instead of O(N) layout scan
    let lo = 0;
    let hi = state.pageCount - 1;
    let bestPage = state.currentPage;
    while (lo <= hi) {
      const mid = (lo + hi) >> 1;
      const item = state.scrollCards.get(mid);
      if (!item) break;
      const top = item.card.offsetTop;
      const bot = top + item.card.offsetHeight;
      bestPage = mid;
      if (viewMid < top) {
        hi = mid - 1;
      } else if (viewMid > bot) {
        lo = mid + 1;
      } else {
        break;
      }
    }
    if (bestPage !== state.currentPage) {
      state.currentPage = bestPage;
      updatePageUi();
      evictDistantScrollPages(bestPage);
    }
  }

  /* ==================== Single-Page / Deep-Zoom Mode ==================== */
  function getSingleBaseSize() {
    const meta = state.pageMetaCache.get(state.currentPage) || { width: 612, height: 792 };
    const pad = isMobile() ? 14 : 36;
    const availW = Math.max(80, state.vpW - pad * 2);
    const availH = Math.max(80, state.vpH - pad * 2);
    const aspect = meta.width / Math.max(1, meta.height);
    let baseW = availW;
    let baseH = baseW / aspect;
    if (baseH > availH) {
      baseH = availH;
      baseW = baseH * aspect;
    }
    return { baseW, baseH, availW, availH };
  }

  function getSinglePageRect() {
    const { baseW, baseH } = getSingleBaseSize();
    const w = baseW * state.zoom;
    const h = baseH * state.zoom;
    const left = (state.vpW - w) * 0.5 + state.panX;
    const top = (state.vpH - h) * 0.5 + state.panY;
    return { left, top, width: w, height: h };
  }

  function clampSinglePan() {
    const { baseW, baseH } = getSingleBaseSize();
    const w = baseW * state.zoom;
    const h = baseH * state.zoom;
    const margin = 48;
    const maxX = Math.max(0, (w - state.vpW) * 0.5 + margin);
    const maxY = Math.max(0, (h - state.vpH) * 0.5 + margin);
    state.panX = clamp(state.panX, -maxX, maxX);
    state.panY = clamp(state.panY, -maxY, maxY);
  }

  function resizeSingleCanvas() {
    const rect = el.singleContainer.getBoundingClientRect();
    if (rect.width < 10 || rect.height < 10) return;
    state.vpW = rect.width;
    state.vpH = rect.height;
    state.dpr = getEffectiveDpr();
    el.canvas.width = Math.round(state.vpW * state.dpr);
    el.canvas.height = Math.round(state.vpH * state.dpr);
    if (state.fitMode === 'width') {
      const { baseW, availW } = getSingleBaseSize();
      state.zoom = clamp(availW / baseW, 0.25, 1000000);
      state.panX = 0;
    } else if (state.fitMode === 'page') {
      state.zoom = 1;
      state.panX = 0;
      state.panY = 0;
    }
    clampSinglePan();
    paintSingleCanvas();
    syncSingleOverlays();
    scheduleSingleTileFetch(true);
  }

  function paintSingleCanvas() {
    if (state.viewMode !== 'single') return;
    const dpr = state.dpr;
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    const bg = getComputedStyle(document.documentElement).getPropertyValue('--bg-canvas').trim() || '#efeee9';
    ctx.fillStyle = bg;
    ctx.fillRect(0, 0, state.vpW, state.vpH);

    const r = getSinglePageRect();
    ctx.save();
    ctx.shadowColor = 'rgba(0,0,0,0.12)';
    ctx.shadowBlur = 22;
    ctx.shadowOffsetY = 6;
    ctx.fillStyle = '#ffffff';
    ctx.fillRect(r.left, r.top, r.width, r.height);
    ctx.restore();

    ctx.save();
    ctx.beginPath();
    ctx.rect(r.left, r.top, r.width, r.height);
    ctx.clip();

    // Draw pinned full-page overview first (never evicted while on this page -> 0 white flash on zoom-out)
    const baseImg = (state.singleBaseBitmap &&
                     state.singleBaseBitmap.file === state.currentFile &&
                     state.singleBaseBitmap.page0 === state.currentPage)
      ? state.singleBaseBitmap.img
      : (state.singleBaseKey && state.bitmapCache.get(state.singleBaseKey)
          ? state.bitmapCache.get(state.singleBaseKey).img : null);
    if (baseImg) {
      ctx.drawImage(baseImg, r.left, r.top, r.width, r.height);
    }

    // Overlay crisp high-res viewport tile if available
    if (state.activeTile && state.activeTile.page0 === state.currentPage && state.activeTile.img) {
      const t = state.activeTile;
      const tx = r.left + t.vx0 * r.width;
      const ty = r.top + t.vy0 * r.height;
      const tw = (t.vx1 - t.vx0) * r.width;
      const th = (t.vy1 - t.vy0) * r.height;
      ctx.drawImage(t.img, tx, ty, tw, th);
    }
    ctx.restore();
    updateMinimap();
  }

  function formatPhysicalSheet(meta) {
    if (!meta) return '';
    const uu = Number(meta.userUnit || meta.user_unit || 1) || 1;
    const wMm = (meta.width || 612) * uu * (25.4 / 72);
    const hMm = (meta.height || 792) * uu * (25.4 / 72);
    if (wMm >= 1e6 || hMm >= 1e6) {
      return `${(wMm / 1e6).toFixed(0)}x${(hMm / 1e6).toFixed(0)} km`;
    }
    if (wMm >= 1500 || hMm >= 1500) {
      return `${(wMm / 1000).toFixed(1)}x${(hMm / 1000).toFixed(1)} m`;
    }
    return `${Math.round(wMm)}x${Math.round(hMm)} mm`;
  }

  function updateMinimap() {
    if (!el.minimap) return;
    if (state.viewMode !== 'single' || !state.currentFile) {
      el.minimap.classList.add('hidden');
      return;
    }
    const meta = state.pageMetaCache.get(state.currentPage) || state.pagesSample[0];
    const uu = Number((meta && (meta.userUnit || meta.user_unit)) || 1) || 1;
    const isLarge = !!(meta && (Math.max(meta.width || 0, meta.height || 0) >= 1200 || uu > 1.01));
    const show = state.zoom > 1.25 || isLarge;
    el.minimap.classList.toggle('hidden', !show);
    if (!show) return;

    const aspect = (meta && meta.width && meta.height) ? (meta.width / meta.height) : 1.414;
    el.minimapBody.style.aspectRatio = `${clamp(aspect, 0.55, 2.2)}`;

    const wantKey = `${state.currentFile}::${state.currentPage}`;
    const baseImgMm = (state.singleBaseBitmap &&
                       state.singleBaseBitmap.file === state.currentFile &&
                       state.singleBaseBitmap.page0 === state.currentPage)
      ? state.singleBaseBitmap.img
      : (state.singleBaseKey && state.bitmapCache.get(state.singleBaseKey)
          ? state.bitmapCache.get(state.singleBaseKey).img : null);
    if (baseImgMm && el.minimapImg.dataset.key !== wantKey) {
      // Reuse already-decoded overview bitmap instead of firing a duplicate heavy render!
      try {
        const tmp = document.createElement('canvas');
        const tw = aspect >= 1 ? 320 : Math.max(120, Math.round(320 * aspect));
        const th = aspect >= 1 ? Math.max(120, Math.round(320 / aspect)) : 320;
        tmp.width = tw;
        tmp.height = th;
        tmp.getContext('2d').drawImage(baseImgMm, 0, 0, tw, th);
        el.minimapImg.src = tmp.toDataURL('image/png');
        el.minimapImg.dataset.key = wantKey;
      } catch (_) {}
    }

    const zoomTxt = state.zoom >= 10 ? `${Math.round(state.zoom)}x` : `${Math.round(state.zoom * 100)}%`;
    const sheetTxt = formatPhysicalSheet(meta);
    el.minimapSheet.textContent = sheetTxt ? `${sheetTxt} · ${zoomTxt}` : zoomTxt;

    const r = getSinglePageRect();
    const vx0 = clamp((0 - r.left) / Math.max(1e-9, r.width), 0, 1);
    const vy0 = clamp((0 - r.top) / Math.max(1e-9, r.height), 0, 1);
    const vx1 = clamp((state.vpW - r.left) / Math.max(1e-9, r.width), 0, 1);
    const vy1 = clamp((state.vpH - r.top) / Math.max(1e-9, r.height), 0, 1);
    el.minimapRect.style.left = `${vx0 * 100}%`;
    el.minimapRect.style.top = `${vy0 * 100}%`;
    el.minimapRect.style.width = `${Math.max(3, (vx1 - vx0) * 100)}%`;
    el.minimapRect.style.height = `${Math.max(3, (vy1 - vy0) * 100)}%`;
  }

  function flyToNormalized(cx, cy, targetZoom) {
    if (state.viewMode !== 'single') {
      state.viewMode = 'single';
      applyViewMode();
    }
    const next = clamp(targetZoom ?? state.zoom, 0.25, 1000000);
    state.zoom = next;
    state.fitMode = next <= 1.01 ? 'page' : 'custom';
    const { baseW, baseH } = getSingleBaseSize();
    const nw = baseW * next;
    const nh = baseH * next;
    state.panX = (0.5 - clamp(cx, 0, 1)) * nw;
    state.panY = (0.5 - clamp(cy, 0, 1)) * nh;
    clampSinglePan();
    updateZoomUi();
    paintSingleCanvas();
    syncSingleOverlays();
    scheduleSingleTileFetch(true);
  }

  function scheduleSingleTileFetch(immediate = false) {
    clearTimeout(state.tileDebounce);
    if (immediate) {
      fetchSingleTiles();
    } else {
      state.tileDebounce = setTimeout(fetchSingleTiles, 120);
    }
  }

  async function fetchSingleTiles() {
    if (state.viewMode !== 'single' || !state.currentFile) return;
    const page0 = state.currentPage;
    const r = getSinglePageRect();
    const dpr = state.dpr;

    const maxDim = getMaxTileDim();
    if (state.zoom <= 1.25) {
      const w = Math.min(maxDim, Math.max(360, Math.round(r.width * dpr)));
      const h = Math.min(Math.round(maxDim * 1.35), Math.max(360, Math.round(r.height * dpr)));
      // If we already have a crisp pinned overview for this page, zooming back out is 0 ms / 0 requests!
      if (state.singleBaseBitmap &&
          state.singleBaseBitmap.file === state.currentFile &&
          state.singleBaseBitmap.page0 === page0 &&
          state.singleBaseBitmap.w >= w * 0.85) {
        state.activeTile = null;
        paintSingleCanvas();
        return;
      }
      const qs = new URLSearchParams({ file: state.currentFile, page: String(page0), w: String(w), h: String(h) }).toString();
      try {
        const { img, renderMs, hit } = await fetchTileBitmap(page0, w, h, null);
        if (state.currentPage === page0) {
          if (state.singleBaseBitmap && state.singleBaseBitmap.img && state.singleBaseBitmap.img !== img) {
            const inCache = [...state.bitmapCache.values()].some(v => v && v.img === state.singleBaseBitmap.img);
            if (!inCache && typeof state.singleBaseBitmap.img.close === 'function') {
              try { state.singleBaseBitmap.img.close(); } catch (_) {}
            }
          }
          state.singleBaseBitmap = { file: state.currentFile, page0, img, w, h };
          state.singleBaseKey = qs;
          state.activeTile = null;
          paintSingleCanvas();
          updateRenderLatency(renderMs, hit);
        }
      } catch (_) {}
      return;
    }

    // Compute visible normalized viewport rect for deep zoom
    const vx0 = clamp((0 - r.left) / r.width, 0, 1);
    const vy0 = clamp((0 - r.top) / r.height, 0, 1);
    const vx1 = clamp((state.vpW - r.left) / r.width, 0, 1);
    const vy1 = clamp((state.vpH - r.top) / r.height, 0, 1);
    if (vx1 - vx0 < 1e-9 || vy1 - vy0 < 1e-9) return;

    const visW = Math.min(maxDim, Math.max(256, Math.round((vx1 - vx0) * r.width * dpr)));
    const visH = Math.min(maxDim, Math.max(256, Math.round((vy1 - vy0) * r.height * dpr)));

    if (state.tileAbort) { try { state.tileAbort.abort(); } catch (_) {} }
    state.tileAbort = new AbortController();
    try {
      const { img, renderMs, hit } = await fetchTileBitmap(page0, visW, visH, { vx0, vy0, vx1, vy1 }, state.tileAbort.signal);
      if (state.currentPage === page0) {
        state.activeTile = { page0, vx0, vy0, vx1, vy1, img };
        paintSingleCanvas();
        updateRenderLatency(renderMs, hit);
      }
    } catch (_) {}
  }

  async function goToSinglePage(page0) {
    const p = clamp(page0, 0, state.pageCount - 1);
    if (p !== state.currentPage) clearSingleBaseBitmap();
    state.currentPage = p;
    state.activeTile = null;
    await fetchPageMeta(p);
    resizeSingleCanvas();
    updatePageUi();
    updateZoomUi();
    fetchPageText(p).then(() => syncSingleOverlays());
    fetchPageAnnotations(p).then(() => syncSingleOverlays());
  }

  function syncSingleOverlays() {
    if (state.viewMode !== 'single') return;
    const r = getSinglePageRect();
    el.singleTextLayer.style.left = `${r.left}px`;
    el.singleTextLayer.style.top = `${r.top}px`;
    el.singleTextLayer.style.width = `${r.width}px`;
    el.singleTextLayer.style.height = `${r.height}px`;

    const spans = state.textCache.get(state.currentPage) || [];
    populateTextLayer(el.singleTextLayer, spans, r.width, r.height, state.currentPage);

    el.singleSearchLayer.style.left = `${r.left}px`;
    el.singleSearchLayer.style.top = `${r.top}px`;
    el.singleSearchLayer.style.width = `${r.width}px`;
    el.singleSearchLayer.style.height = `${r.height}px`;
    renderPageSearchHitsInto(el.singleSearchLayer, state.currentPage, r.width, r.height);

    el.singleAnnotLayer.style.left = `${r.left}px`;
    el.singleAnnotLayer.style.top = `${r.top}px`;
    el.singleAnnotLayer.style.width = `${r.width}px`;
    el.singleAnnotLayer.style.height = `${r.height}px`;
    const annots = state.annotCache.get(state.currentPage) || [];
    renderPageAnnotsInto(el.singleAnnotLayer, annots, state.currentPage, r.width, r.height);
  }

  /* ==================== Unified Navigation & Zoom ==================== */
  function jumpToPage(page0, { recordReturn = false, pulse = false } = {}) {
    const target = clamp(page0, 0, state.pageCount - 1);
    if (recordReturn && target !== state.currentPage && state.returnPage0 === null) {
      state.returnPage0 = state.currentPage;
      updateReturnPosBar();
    }
    if (state.viewMode === 'scroll') {
      scrollToPage(target, true, pulse);
    } else {
      goToSinglePage(target);
    }
  }

  function adjustZoom(factor, anchorX, anchorY) {
    if (state.viewMode === 'scroll') {
      const next = clamp(state.scrollZoom * factor, 0.5, 4.0);
      if (Math.abs(next - state.scrollZoom) < 1e-4) return;
      const ratio = next / state.scrollZoom;
      const prevTop = el.scrollContainer.scrollTop;
      state.scrollZoom = next;
      state.scrollFit = 'custom';
      layoutScrollPages();
      el.scrollContainer.scrollTop = prevTop * ratio;
      updateZoomUi();
      return;
    }

    const next = clamp(state.zoom * factor, 0.25, 1000000);
    const ax = anchorX ?? state.vpW * 0.5;
    const ay = anchorY ?? state.vpH * 0.5;
    const r = getSinglePageRect();
    const nx = (ax - r.left) / Math.max(1e-9, r.width);
    const ny = (ay - r.top) / Math.max(1e-9, r.height);

    state.zoom = next;
    state.fitMode = 'custom';
    const { baseW, baseH } = getSingleBaseSize();
    const nw = baseW * next;
    const nh = baseH * next;
    state.panX = (ax - nx * nw) - (state.vpW - nw) * 0.5;
    state.panY = (ay - ny * nh) - (state.vpH - nh) * 0.5;
    clampSinglePan();
    updateZoomUi();
    paintSingleCanvas();
    syncSingleOverlays();
    scheduleSingleTileFetch(false);
  }

  function toggleFitMode() {
    if (state.viewMode === 'scroll') {
      state.scrollFit = state.scrollFit === 'width' ? 'page' : 'width';
      state.scrollZoom = 1.0;
      layoutScrollPages();
      updateZoomUi();
      toast(state.scrollFit === 'width' ? 'Fit to width' : 'Fit to page');
      return;
    }
    state.fitMode = state.fitMode === 'width' ? 'page' : 'width';
    resizeSingleCanvas();
    updateZoomUi();
  }

  /* ==================== Interactive Text Selection Layer ==================== */
  function populateTextLayer(container, spans, w, h, page0) {
    container.innerHTML = '';
    if (!spans || !spans.length || w < 40 || h < 40) return;
    const frag = document.createDocumentFragment();
    for (const sp of spans) {
      if (!sp.text || !sp.text.trim()) continue;
      const span = document.createElement('span');
      span.className = 'text-span';
      span.dataset.page = String(page0);
      span.dataset.x0 = String(sp.x0);
      span.dataset.y0 = String(sp.y0);
      span.dataset.x1 = String(sp.x1);
      span.dataset.y1 = String(sp.y1);
      const sw = Math.max(4, (sp.x1 - sp.x0) * w);
      const sh = Math.max(8, (sp.y1 - sp.y0) * h);
      span.style.left = `${sp.x0 * w}px`;
      span.style.top = `${sp.y0 * h}px`;
      span.style.fontSize = `${Math.max(7, sh * 0.88)}px`;
      span.style.width = `${sw}px`;
      span.style.height = `${sh}px`;
      span.textContent = sp.text + ' ';
      frag.appendChild(span);
    }
    container.appendChild(frag);
  }

  function hideSelectionPopover() {
    el.selPopover.classList.add('hidden');
    state.pendingSelection = null;
  }

  function handleTextSelectionEnd() {
    if (state.tool !== 'select') return;
    const sel = window.getSelection();
    if (!sel || sel.isCollapsed) {
      hideSelectionPopover();
      return;
    }
    const text = sel.toString().replace(/\s+/g, ' ').trim();
    if (text.length < 2) {
      hideSelectionPopover();
      return;
    }
    const anchorEl = sel.anchorNode && sel.anchorNode.nodeType === 3 ? sel.anchorNode.parentElement : sel.anchorNode;
    if (!anchorEl || !anchorEl.closest || !anchorEl.closest('.text-layer')) {
      hideSelectionPopover();
      return;
    }

    const range = sel.getRangeAt(0);
    const rect = range.getBoundingClientRect();
    const layer = anchorEl.closest('.text-layer');
    const lRect = layer.getBoundingClientRect();
    const page0 = Number(anchorEl.dataset.page ?? state.currentPage);

    const normRect = {
      x0: clamp((rect.left - lRect.left) / Math.max(1, lRect.width), 0, 1),
      y0: clamp((rect.top - lRect.top) / Math.max(1, lRect.height), 0, 1),
      x1: clamp((rect.right - lRect.left) / Math.max(1, lRect.width), 0, 1),
      y1: clamp((rect.bottom - lRect.top) / Math.max(1, lRect.height), 0, 1)
    };
    state.pendingSelection = { page0, text, rect: normRect };

    const px = clamp(rect.left + rect.width * 0.5, 160, window.innerWidth - 160);
    const py = Math.max(58, rect.top - 10);
    el.selPopover.style.left = `${px}px`;
    el.selPopover.style.top = `${py}px`;
    el.selPopover.classList.remove('hidden');
  }

  /* ==================== Annotations & Overlays ==================== */
  function renderPageSearchHitsInto(container, page0, w, h) {
    container.innerHTML = '';
    if (!state.findHits.length) return;
    state.findHits.forEach((hit, idx) => {
      if (hit.page !== page0) return;
      const box = document.createElement('div');
      box.className = 'search-hit-box' + (idx === state.findIdx ? ' active' : '');
      box.style.left = `${hit.x0 * w}px`;
      box.style.top = `${hit.y0 * h}px`;
      box.style.width = `${Math.max(8, (hit.x1 - hit.x0) * w)}px`;
      box.style.height = `${Math.max(10, (hit.y1 - hit.y0) * h)}px`;
      container.appendChild(box);
    });
  }

  function renderPageAnnotsInto(container, annots, page0, w, h) {
    container.innerHTML = '';
    if (!annots || !annots.length) return;
    for (const a of annots) {
      const sub = (a.subtype || '').toLowerCase();
      if (sub === 'highlight') {
        const div = document.createElement('div');
        div.className = 'annot-highlight';
        div.style.left = `${a.x0 * w}px`;
        div.style.top = `${a.y0 * h}px`;
        div.style.width = `${Math.max(10, (a.x1 - a.x0) * w)}px`;
        div.style.height = `${Math.max(10, (a.y1 - a.y0) * h)}px`;
        div.style.background = rgbToCss(a.color, 0.42);
        div.title = a.contents || 'Highlight';
        div.addEventListener('click', e => {
          e.stopPropagation();
          showAnnotViewPopover(a, page0, e.clientX, e.clientY);
        });
        container.appendChild(div);
      } else {
        const pin = document.createElement('button');
        pin.className = 'annot-pin';
        pin.style.left = `${a.x0 * w}px`;
        pin.style.top = `${a.y0 * h}px`;
        pin.style.background = rgbToCss(a.color, 1);
        pin.title = a.contents || 'Sticky note';
        pin.innerHTML = '<svg width="11" height="11" viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round"><path d="M3 4h10M3 8h8M3 12h5"/></svg>';
        pin.addEventListener('click', e => {
          e.stopPropagation();
          showAnnotViewPopover(a, page0, e.clientX, e.clientY);
        });
        container.appendChild(pin);
      }
    }
  }

  function refreshPageOverlays(page0) {
    if (state.viewMode === 'scroll') {
      const item = state.scrollCards.get(page0);
      if (item) {
        const w = item.card.clientWidth;
        const h = item.card.clientHeight;
        renderPageSearchHitsInto(item.searchLayer, page0, w, h);
        renderPageAnnotsInto(item.annotLayer, state.annotCache.get(page0) || [], page0, w, h);
      }
    } else if (page0 === state.currentPage) {
      syncSingleOverlays();
    }
    if (state.sidebarTab === 'notes') renderNotesPane();
  }

  function hideAnnotPopover() {
    el.annotPopover.classList.add('hidden');
  }

  function showAnnotViewPopover(annot, page0, cx, cy) {
    const canDel = annot.source !== 'pdf';
    el.annotPopover.innerHTML = `
      <div class="annot-pop-head">
        <span class="annot-pop-author">
          <span class="note-swatch" style="background:${rgbToCss(annot.color)}"></span>
          ${escHtml(annot.author || (annot.subtype === 'Highlight' ? 'Highlight' : 'Note'))}
        </span>
        <button id="pop-close" class="icon-btn icon-btn-sm">✕</button>
      </div>
      <p class="annot-pop-text">${escHtml(annot.contents || 'No comment text')}</p>
      <div class="annot-pop-foot">
        <span class="pane-caption">Page ${page0 + 1} · ${escHtml(annot.subtype || 'Note')}</span>
        ${canDel ? '<button id="pop-delete" class="btn-ghost-sm btn-danger-sm">Delete</button>' : '<span class="pane-caption">Embedded</span>'}
      </div>
    `;
    positionPopover(el.annotPopover, cx, cy);
    $('pop-close').addEventListener('click', hideAnnotPopover);
    const delBtn = $('pop-delete');
    if (delBtn) {
      delBtn.addEventListener('click', async () => {
        try {
          const data = await apiJson(
            `/api/doc/annotations?file=${encodeURIComponent(state.currentFile)}&page=${page0}&id=${encodeURIComponent(annot.id)}`,
            { method: 'DELETE' }
          );
          state.annotCache.set(page0, data.annotations || []);
          refreshPageOverlays(page0);
          hideAnnotPopover();
          toast('Annotation deleted');
        } catch (err) {
          toast(`Delete failed: ${err.message}`);
        }
      });
    }
  }

  function showAnnotCreatePopover(page0, normRect, subtype, cx, cy, initialText = '') {
    let chosenColor = ANNOT_PALETTE[0].rgb;
    el.annotPopover.innerHTML = `
      <div class="annot-pop-head">
        <span class="annot-pop-author">New ${subtype === 'Highlight' ? 'Highlight' : 'Sticky Note'} · p. ${page0 + 1}</span>
        <button id="pop-close" class="icon-btn icon-btn-sm">✕</button>
      </div>
      <textarea id="pop-text" class="annot-pop-input" placeholder="Write a note…">${escHtml(initialText)}</textarea>
      <div class="annot-pop-foot">
        <div class="sel-colors">
          ${ANNOT_PALETTE.map((c, i) => `<button class="sel-dot" data-idx="${i}" style="background:${c.hex};border-color:${i === 0 ? 'var(--ink)' : 'transparent'}"></button>`).join('')}
        </div>
        <div>
          <button id="pop-cancel" class="btn-ghost-sm">Cancel</button>
          <button id="pop-save" class="btn-primary-sm">Save</button>
        </div>
      </div>
    `;
    positionPopover(el.annotPopover, cx, cy);
    const txtEl = $('pop-text');
    setTimeout(() => txtEl.focus(), 20);
    el.annotPopover.querySelectorAll('.sel-dot').forEach(dot => {
      dot.addEventListener('click', () => {
        const idx = Number(dot.dataset.idx);
        chosenColor = ANNOT_PALETTE[idx].rgb;
        el.annotPopover.querySelectorAll('.sel-dot').forEach((d, j) => {
          d.style.borderColor = j === idx ? 'var(--ink)' : 'transparent';
        });
      });
    });
    $('pop-close').addEventListener('click', hideAnnotPopover);
    $('pop-cancel').addEventListener('click', hideAnnotPopover);
    $('pop-save').addEventListener('click', async () => {
      await saveAnnotation(page0, {
        subtype,
        author: 'You',
        contents: txtEl.value.trim() || (subtype === 'Highlight' ? 'Highlighted passage' : 'Note'),
        ...normRect,
        color: chosenColor
      });
      hideAnnotPopover();
      setTool('select');
    });
  }

  async function saveAnnotation(page0, payload) {
    try {
      const data = await apiJson('/api/doc/annotations', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ file: state.currentFile, page: page0, ...payload })
      });
      state.annotCache.set(page0, data.annotations || []);
      refreshPageOverlays(page0);
      toast(`${payload.subtype || 'Note'} saved`);
    } catch (err) {
      toast(`Failed to save: ${err.message}`);
    }
  }

  function positionPopover(pop, cx, cy) {
    pop.classList.remove('hidden');
    const pw = pop.offsetWidth || 290;
    const ph = pop.offsetHeight || 160;
    const x = clamp(cx + 10, 12, window.innerWidth - pw - 12);
    const y = clamp(cy + 10, 56, window.innerHeight - ph - 12);
    pop.style.left = `${x}px`;
    pop.style.top = `${y}px`;
  }

  /* ==================== Page Interactions (Crop / Highlight / Note / Pan) ==================== */
  function wirePageCardInteractions(card, page0) {
    let drag = null;
    card.addEventListener('pointerdown', e => {
      if (state.tool === 'select') return;
      if (state.tool === 'pan') {
        drag = { kind: 'scrollpan', startX: e.clientX, startY: e.clientY, sLeft: el.scrollContainer.scrollLeft, sTop: el.scrollContainer.scrollTop };
        el.stage.classList.add('dragging');
        card.setPointerCapture(e.pointerId);
        return;
      }
      const r = card.getBoundingClientRect();
      const nx = clamp((e.clientX - r.left) / r.width, 0, 1);
      const ny = clamp((e.clientY - r.top) / r.height, 0, 1);
      if (state.tool === 'note') {
        showAnnotCreatePopover(page0, { x0: nx, y0: ny, x1: clamp(nx + 0.03, 0, 1), y1: clamp(ny + 0.03, 0, 1) }, 'Text', e.clientX, e.clientY);
        return;
      }
      if (state.tool === 'crop' || state.tool === 'highlight') {
        const box = document.createElement('div');
        box.className = state.tool === 'crop' ? 'crop-selection-box' : 'drag-rect-box';
        card.appendChild(box);
        drag = { kind: state.tool, box, rect: r, x0: nx, y0: ny, x1: nx, y1: ny };
        card.setPointerCapture(e.pointerId);
      }
    });

    card.addEventListener('pointermove', e => {
      if (!drag) return;
      if (drag.kind === 'scrollpan') {
        el.scrollContainer.scrollLeft = drag.sLeft - (e.clientX - drag.startX);
        el.scrollContainer.scrollTop = drag.sTop - (e.clientY - drag.startY);
        return;
      }
      drag.x1 = clamp((e.clientX - drag.rect.left) / drag.rect.width, 0, 1);
      drag.y1 = clamp((e.clientY - drag.rect.top) / drag.rect.height, 0, 1);
      const lx = Math.min(drag.x0, drag.x1) * drag.rect.width;
      const ly = Math.min(drag.y0, drag.y1) * drag.rect.height;
      const lw = Math.abs(drag.x1 - drag.x0) * drag.rect.width;
      const lh = Math.abs(drag.y1 - drag.y0) * drag.rect.height;
      drag.box.style.left = `${lx}px`;
      drag.box.style.top = `${ly}px`;
      drag.box.style.width = `${lw}px`;
      drag.box.style.height = `${lh}px`;
    });

    card.addEventListener('pointerup', e => {
      if (!drag) return;
      if (drag.kind === 'scrollpan') {
        el.stage.classList.remove('dragging');
        drag = null;
        return;
      }
      drag.box.remove();
      const x0 = Math.min(drag.x0, drag.x1), x1 = Math.max(drag.x0, drag.x1);
      const y0 = Math.min(drag.y0, drag.y1), y1 = Math.max(drag.y0, drag.y1);
      const kind = drag.kind;
      drag = null;
      if (x1 - x0 < 0.01 || y1 - y0 < 0.01) return;
      if (kind === 'crop') {
        state.smartContext = { type: 'region', page0, region: { x0, y0, x1, y1 } };
        updateSmartContextBar();
        setTool('select');
        setSmartOpen(true);
        toast(`Region on p. ${page0 + 1} attached`);
      } else if (kind === 'highlight') {
        saveAnnotation(page0, { subtype: 'Highlight', author: 'You', contents: 'Highlighted area', x0, y0, x1, y1, color: ANNOT_PALETTE[0].rgb });
        setTool('select');
      }
    });
  }

  /* ==================== Sidebar Rendering ==================== */
  function renderDocMeta(meta) {
    const info = friendlyDocInfo(state.currentFile);
    const p0 = state.pagesSample[0];
    const dims = p0 ? `${Math.round(p0.width)} × ${Math.round(p0.height)} pt` : '';
    el.docMetaCard.innerHTML = `
      <strong>${escHtml(info.label)}</strong>
      <div>${fmtNum(state.pageCount)} ${state.pageCount === 1 ? 'page' : 'pages'}${dims ? ' · ' + dims : ''}</div>
      <div>BestPDF Engine v${escHtml(meta.version || '0.1.0')}</div>
    `;
  }

  function renderOutlines() {
    el.outlinesList.innerHTML = '';
    if (!state.outlines.length) {
      el.outlinesList.innerHTML = '<div class="pane-empty">No table of contents in this document.</div>';
      return;
    }
    const frag = document.createDocumentFragment();
    for (const item of state.outlines) {
      const btn = document.createElement('button');
      btn.className = 'outline-item';
      btn.dataset.page = String(item.page);
      btn.style.paddingLeft = `${8 + Math.min(item.level || 0, 4) * 14}px`;
      btn.innerHTML = `<span>${escHtml(item.title)}</span><span class="outline-page">${fmtNum((item.page || 0) + 1)}</span>`;
      btn.addEventListener('click', () => {
        jumpToPage(item.page || 0, { pulse: true });
        if (isCompactSidebar()) setSidebarOpen(false);
      });
      frag.appendChild(btn);
    }
    el.outlinesList.appendChild(frag);
    updateActiveOutline();
  }

  function updateActiveOutline() {
    let bestBtn = null;
    el.outlinesList.querySelectorAll('.outline-item').forEach(btn => {
      btn.classList.remove('active');
      if (Number(btn.dataset.page) <= state.currentPage) bestBtn = btn;
    });
    if (bestBtn) bestBtn.classList.add('active');
  }

  function renderThumbnails() {
    el.thumbsGrid.innerHTML = '';
    if (!state.currentFile) return;

    const maxThumbs = Math.min(state.pageCount, 48);
    let start = 0;
    if (state.pageCount > 48) {
      start = clamp(state.currentPage - 12, 0, state.pageCount - 48);
      const note = document.createElement('div');
      note.className = 'thumbs-jump-note';
      note.textContent = `Showing pages ${fmtNum(start + 1)}–${fmtNum(start + maxThumbs)} of ${fmtNum(state.pageCount)}. Use ⌘K or :page to jump anywhere.`;
      el.thumbsGrid.appendChild(note);
    }

    const frag = document.createDocumentFragment();
    for (let i = 0; i < maxThumbs; i++) {
      const p = start + i;
      const btn = document.createElement('button');
      btn.className = 'thumb-card' + (p === state.currentPage ? ' active' : '');
      btn.dataset.page = String(p);
      btn.innerHTML = `
        <div class="thumb-img-wrap">
          <img loading="lazy" alt="Page ${p + 1}" src="/api/doc/tile?file=${encodeURIComponent(state.currentFile)}&page=${p}&w=220&h=286">
        </div>
        <span class="thumb-num">${fmtNum(p + 1)}</span>
      `;
      btn.addEventListener('click', () => {
        jumpToPage(p, { pulse: true });
        if (isCompactSidebar()) setSidebarOpen(false);
      });
      frag.appendChild(btn);
    }
    el.thumbsGrid.appendChild(frag);
  }

  async function renderNotesPane() {
    const annots = await fetchPageAnnotations(state.currentPage);
    el.notesCountLabel.textContent = `${annots.length} ${annots.length === 1 ? 'annotation' : 'annotations'} on p. ${state.currentPage + 1}`;
    el.notesList.innerHTML = '';
    if (!annots.length) {
      el.notesList.innerHTML = '<div class="pane-empty">No notes or highlights on this page yet. Select text or pick the Note tool to add one.</div>';
      return;
    }
    for (const a of annots) {
      const card = document.createElement('div');
      card.className = 'note-card';
      card.innerHTML = `
        <div class="note-card-head">
          <span class="note-card-author"><span class="note-swatch" style="background:${rgbToCss(a.color)}"></span>${escHtml(a.author || a.subtype || 'Note')}</span>
          <span class="pane-caption">${escHtml(a.subtype || 'Note')}</span>
        </div>
        <div class="note-card-body">${escHtml(a.contents || 'Highlighted passage')}</div>
      `;
      card.addEventListener('click', () => {
        if (isCompactSidebar()) setSidebarOpen(false);
        jumpToPage(state.currentPage, { pulse: true });
      });
      el.notesList.appendChild(card);
    }
  }

  function renderLibraryPane() {
    el.libraryList.innerHTML = '';
    const samples = state.files.filter(f => !MONSTER_MAP.has(baseName(f.path || f.id || f.name)));
    const monsters = state.files.filter(f => MONSTER_MAP.has(baseName(f.path || f.id || f.name)));

    const addGroup = (title, list) => {
      if (!list.length) return;
      const h = document.createElement('div');
      h.className = 'lib-section';
      h.textContent = title;
      el.libraryList.appendChild(h);

      for (const f of list) {
        const fid = f.path || f.id || f.file || f.name;
        const info = friendlyDocInfo(fid);
        const wrap = document.createElement('div');
        wrap.className = 'lib-item' + (fid === state.currentFile ? ' active' : '');
        wrap.innerHTML = `
          <div class="lib-item-top">
            <span class="lib-item-name">${escHtml(info.label)}</span>
            <span class="cmd-item-tag">${escHtml(f.sizeHuman || formatBytes(f.size || 0))}</span>
          </div>
          <div class="lib-item-desc">${escHtml(info.desc)}</div>
        `;
        wrap.style.cursor = 'pointer';
        wrap.addEventListener('click', () => {
          openDocument(fid, 0);
          if (isCompactSidebar()) setSidebarOpen(false);
        });
        if (info.presets) {
          const pr = document.createElement('div');
          pr.className = 'lib-presets';
          for (const preset of info.presets) {
            const chip = document.createElement('button');
            chip.className = 'lib-preset-chip';
            chip.textContent = preset.label;
            chip.addEventListener('click', e => {
              e.stopPropagation();
              if (preset.page) {
                openDocument(fid, preset.page - 1);
              } else {
                openDocument(fid, 0).then(() => flyToNormalized(preset.cx ?? 0.5, preset.cy ?? 0.5, preset.zoom ?? 1));
              }
              if (isCompactSidebar()) setSidebarOpen(false);
            });
            pr.appendChild(chip);
          }
          wrap.appendChild(pr);
        }
        el.libraryList.appendChild(wrap);
      }
    };

    addGroup('Documents & Samples', samples);
    addGroup('PDF Arena Stress Tests', monsters);
  }

  function formatBytes(b) {
    if (!b) return '';
    if (b >= 1e9) return (b / 1e9).toFixed(1) + ' GB';
    if (b >= 1e6) return (b / 1e6).toFixed(1) + ' MB';
    if (b >= 1e3) return Math.round(b / 1e3) + ' KB';
    return b + ' B';
  }

  function renderMonsterBar() {
    const info = friendlyDocInfo(state.currentFile);
    if (!info.presets) {
      el.monsterBar.classList.add('hidden');
      el.monsterBar.innerHTML = '';
      return;
    }
    el.monsterBar.innerHTML = '';
    for (const p of info.presets) {
      const btn = document.createElement('button');
      btn.className = 'monster-chip';
      if (p.page) {
        btn.dataset.page = String(p.page - 1);
      } else if (p.zoom !== undefined) {
        btn.dataset.zoom = String(p.zoom);
      }
      btn.textContent = p.label;
      btn.addEventListener('click', () => {
        if (p.page) {
          jumpToPage(p.page - 1);
        } else {
          flyToNormalized(p.cx ?? 0.5, p.cy ?? 0.5, p.zoom ?? 1);
          el.monsterBar.querySelectorAll('.monster-chip').forEach(c => c.classList.toggle('active', c === btn));
        }
      });
      el.monsterBar.appendChild(btn);
    }
    el.monsterBar.classList.remove('hidden');
    updateMonsterBarActive();
  }

  function updateMonsterBarActive() {
    el.monsterBar.querySelectorAll('.monster-chip').forEach(c => {
      if (c.dataset.page !== undefined) {
        c.classList.toggle('active', Number(c.dataset.page) === state.currentPage);
      } else if (c.dataset.zoom !== undefined) {
        const z = Number(c.dataset.zoom);
        c.classList.toggle('active', Math.abs(state.zoom - z) < Math.max(0.2, z * 0.15));
      }
    });
  }

  /* ==================== Live Find-in-PDF ==================== */
  function openFindBar() {
    el.findBar.classList.remove('hidden');
    el.btnFind.classList.add('active');
    setTimeout(() => { el.inputFind.focus(); el.inputFind.select(); }, 20);
  }

  function closeFindBar() {
    el.findBar.classList.add('hidden');
    el.btnFind.classList.remove('active');
    state.findHits = [];
    state.findIdx = -1;
    el.findResultsList.classList.add('hidden');
    el.findStatus.textContent = '';
    refreshAllVisibleOverlays();
  }

  function refreshAllVisibleOverlays() {
    if (state.viewMode === 'scroll') {
      state.scrollCards.forEach((item, p) => {
        renderPageSearchHitsInto(item.searchLayer, p, item.card.clientWidth, item.card.clientHeight);
      });
    } else {
      syncSingleOverlays();
    }
  }

  async function runFind(query) {
    const q = query.trim();
    state.findQuery = q;
    if (!q) {
      state.findHits = [];
      state.findIdx = -1;
      el.findStatus.textContent = '';
      el.findResultsList.classList.add('hidden');
      refreshAllVisibleOverlays();
      return;
    }
    el.findStatus.textContent = '…';
    try {
      const data = await apiJson(`/api/doc/search?file=${encodeURIComponent(state.currentFile)}&q=${encodeURIComponent(q)}&max=120`);
      if (state.findQuery !== q) return;
      state.findHits = Array.isArray(data.hits) ? data.hits : [];
      state.findIdx = state.findHits.length ? 0 : -1;
      renderFindResults();
      if (state.findIdx >= 0) navigateFindHit(0);
      else refreshAllVisibleOverlays();
    } catch (_) {
      el.findStatus.textContent = 'err';
    }
  }

  function renderFindResults() {
    if (!state.findHits.length) {
      el.findStatus.textContent = '0 / 0';
      el.findResultsList.classList.add('hidden');
      return;
    }
    el.findStatus.textContent = `${state.findIdx + 1} / ${state.findHits.length}`;
    el.findResultsList.innerHTML = '';
    state.findHits.slice(0, 30).forEach((hit, idx) => {
      const row = document.createElement('button');
      row.className = 'find-hit-row' + (idx === state.findIdx ? ' active' : '');
      row.innerHTML = `<span class="find-hit-snippet">${escHtml(hit.snippet || state.findQuery)}</span><span class="find-hit-pg">p. ${hit.page + 1}</span>`;
      row.addEventListener('click', () => navigateFindHit(idx));
      el.findResultsList.appendChild(row);
    });
    el.findResultsList.classList.remove('hidden');
  }

  function navigateFindHit(idx) {
    if (!state.findHits.length) return;
    state.findIdx = ((idx % state.findHits.length) + state.findHits.length) % state.findHits.length;
    const hit = state.findHits[state.findIdx];
    el.findStatus.textContent = `${state.findIdx + 1} / ${state.findHits.length}`;
    el.findResultsList.querySelectorAll('.find-hit-row').forEach((r, i) => r.classList.toggle('active', i === state.findIdx));
    jumpToPage(hit.page, { pulse: true });
    refreshAllVisibleOverlays();
  }

  /* ==================== Command Palette (Cmd+K) ==================== */
  function openCommandPalette() {
    state.cmdOpen = true;
    el.cmdBackdrop.classList.remove('hidden');
    el.cmdInput.value = '';
    renderCommandItems('');
    setTimeout(() => el.cmdInput.focus(), 20);
  }

  function closeCommandPalette() {
    state.cmdOpen = false;
    el.cmdBackdrop.classList.add('hidden');
  }

  function renderCommandItems(query) {
    const q = query.trim().toLowerCase();
    const items = [];

    // Direct page jump (:42 or bare integer)
    const pageMatch = q.match(/^:?(\d+)$/);
    if (pageMatch) {
      const pg = clamp(parseInt(pageMatch[1], 10), 1, state.pageCount);
      items.push({ group: 'Jump', title: `Go to page ${fmtNum(pg)}`, sub: `of ${fmtNum(state.pageCount)}`, tag: 'PAGE', run: () => jumpToPage(pg - 1, { pulse: true }) });
    }

    // Documents & Arena Monsters
    for (const f of state.files) {
      const fid = f.path || f.id || f.file || f.name;
      const info = friendlyDocInfo(fid);
      if (!q || info.label.toLowerCase().includes(q) || info.desc.toLowerCase().includes(q)) {
        items.push({
          group: info.badge === 'ARENA' ? 'PDF Arena Stress Tests' : 'Documents',
          title: info.label,
          sub: info.desc,
          tag: info.badge,
          run: () => openDocument(fid, 0)
        });
      }
      if (info.presets) {
        for (const p of info.presets) {
          const lbl = `${info.label} · ${p.label}`;
          if (q && lbl.toLowerCase().includes(q)) {
            items.push({
              group: 'Presets & Details',
              title: lbl,
              sub: info.desc,
              tag: p.page ? 'JUMP' : 'ZOOM',
              run: () => p.page
                ? openDocument(fid, p.page - 1)
                : openDocument(fid, 0).then(() => flyToNormalized(p.cx ?? 0.5, p.cy ?? 0.5, p.zoom ?? 1))
            });
          }
        }
      }
    }

    // Outlines
    for (const o of state.outlines.slice(0, 60)) {
      if (!q || o.title.toLowerCase().includes(q)) {
        items.push({ group: 'Contents', title: o.title, sub: `Page ${fmtNum(o.page + 1)}`, tag: `p.${o.page + 1}`, run: () => jumpToPage(o.page, { pulse: true }) });
      }
    }

    // Actions
    const actions = [
      { title: 'Toggle Smart Assistant', sub: 'Ask questions with clickable citations', tag: 'S', run: () => setSmartOpen(!state.smartOpen) },
      { title: 'Cycle Reading Theme', sub: `Current: ${THEME_LABELS[state.theme]}`, tag: 'T', run: cycleTheme },
      { title: 'Toggle Zen Reading Mode', sub: 'Hide toolbar for distraction-free reading', tag: 'Z', run: () => setZenMode(!state.zenMode) },
      { title: 'Toggle Continuous Scroll / Single Page', sub: `Current: ${state.viewMode}`, tag: 'VIEW', run: toggleViewMode },
      { title: 'Upload PDF from Computer…', sub: 'Open any local PDF with BestPDF engine', tag: 'FILE', run: () => el.inputUploadPdf.click() }
    ];
    for (const a of actions) {
      if (!q || a.title.toLowerCase().includes(q) || a.sub.toLowerCase().includes(q)) {
        items.push({ group: 'Actions', ...a });
      }
    }

    state.cmdItems = items.slice(0, 24);
    state.cmdActiveIdx = 0;
    el.cmdResults.innerHTML = '';

    let lastGroup = '';
    state.cmdItems.forEach((it, idx) => {
      if (it.group !== lastGroup) {
        lastGroup = it.group;
        const g = document.createElement('div');
        g.className = 'cmd-group-label';
        g.textContent = it.group;
        el.cmdResults.appendChild(g);
      }
      const btn = document.createElement('button');
      btn.className = 'cmd-item' + (idx === 0 ? ' active' : '');
      btn.innerHTML = `
        <div class="cmd-item-main">
          <span class="cmd-item-title">${escHtml(it.title)}</span>
          <span class="cmd-item-sub">${escHtml(it.sub)}</span>
        </div>
        <span class="cmd-item-tag">${escHtml(it.tag)}</span>
      `;
      btn.addEventListener('click', () => { closeCommandPalette(); it.run(); });
      btn.addEventListener('mouseenter', () => {
        state.cmdActiveIdx = idx;
        syncCmdActive();
      });
      el.cmdResults.appendChild(btn);
    });

    if (!state.cmdItems.length) {
      el.cmdResults.innerHTML = '<div class="pane-empty">No matching documents, headings, or commands.</div>';
    }
  }

  function syncCmdActive() {
    el.cmdResults.querySelectorAll('.cmd-item').forEach((node, i) => {
      node.classList.toggle('active', i === state.cmdActiveIdx);
      if (i === state.cmdActiveIdx) node.scrollIntoView({ block: 'nearest' });
    });
  }

  /* ==================== Smart AI Assistant ==================== */
  function updateSmartEmptyContext() {
    if (!state.currentFile) return;
    const info = friendlyDocInfo(state.currentFile);
    el.smartContextSub.textContent = `Reading ${info.label} · Page ${fmtNum(state.currentPage + 1)} of ${fmtNum(state.pageCount)}`;
  }

  function updateSmartContextBar() {
    if (!state.smartContext) {
      el.smartContextBar.classList.add('hidden');
      return;
    }
    if (state.smartContext.type === 'text') {
      const q = state.smartContext.text.slice(0, 64) + (state.smartContext.text.length > 64 ? '…' : '');
      el.smartContextText.textContent = `Quote (p. ${state.smartContext.page0 + 1}): "${q}"`;
    } else {
      el.smartContextText.textContent = `Selected region (p. ${state.smartContext.page0 + 1})`;
    }
    el.smartContextBar.classList.remove('hidden');
  }

  function updateReturnPosBar() {
    if (state.returnPage0 === null || state.returnPage0 === state.currentPage) {
      el.returnPosBar.classList.add('hidden');
      return;
    }
    el.returnPosLabel.textContent = `Return to page ${fmtNum(state.returnPage0 + 1)}`;
    el.returnPosBar.classList.remove('hidden');
  }

  function renderSmartMarkdown(md, passages = []) {
    const previewMap = new Map((passages || []).map(p => [p.page, p.snippet]));

    const formatInline = raw => {
      let s = escHtml(raw);
      s = s.replace(/\*\*(.+?)\*\*/g, '<strong>$1</strong>');
      s = s.replace(/\*(.+?)\*/g, '<em>$1</em>');
      s = s.replace(/`([^`]+)`/g, '<code>$1</code>');
      s = s.replace(/\[p\.\s*(\d+)\]/gi, (_, num) => {
        const p1 = parseInt(num, 10);
        const tip = previewMap.get(p1) ? escHtml(`Page ${p1}: ${previewMap.get(p1)}`) : `Jump to page ${p1}`;
        return `<button class="cite-pill" data-cite-page="${p1 - 1}" title="${tip}">p. ${p1}</button>`;
      });
      return s;
    };

    const lines = String(md || '').split('\n');
    const html = [];
    let inList = false;
    let inQuote = false;

    const closeAll = () => {
      if (inList) { html.push('</ul>'); inList = false; }
      if (inQuote) { html.push('</blockquote>'); inQuote = false; }
    };

    for (const line of lines) {
      const t = line.trim();
      if (!t) { closeAll(); continue; }
      if (t.startsWith('> ')) {
        if (inList) { html.push('</ul>'); inList = false; }
        if (!inQuote) { html.push('<blockquote>'); inQuote = true; }
        html.push(`<p>${formatInline(t.slice(2))}</p>`);
      } else if (t.startsWith('- ') || t.startsWith('* ')) {
        if (inQuote) { html.push('</blockquote>'); inQuote = false; }
        if (!inList) { html.push('<ul>'); inList = true; }
        html.push(`<li>${formatInline(t.slice(2))}</li>`);
      } else {
        closeAll();
        html.push(`<p>${formatInline(t)}</p>`);
      }
    }
    closeAll();
    return html.join('');
  }

  async function askSmart(questionText) {
    const q = questionText.trim();
    if (!q || !state.currentFile) return;

    if (state.smartBusy && state.smartAbort) {
      state.smartAbort.abort();
      return;
    }

    el.smartEmpty.classList.add('hidden');
    const userDiv = document.createElement('div');
    userDiv.className = 'msg-user';
    userDiv.textContent = q;
    el.smartMessages.appendChild(userDiv);
    el.smartBody.scrollTop = el.smartBody.scrollHeight;
    el.inputSmartAsk.value = '';

    state.smartBusy = true;
    state.smartAbort = new AbortController();
    el.smartStatusPill.classList.remove('hidden');
    el.iconSendArrow.classList.add('hidden');
    el.iconSendStop.classList.remove('hidden');

    const payload = {
      file: state.currentFile,
      page: state.smartContext ? state.smartContext.page0 : state.currentPage,
      question: q
    };
    if (state.smartContext) {
      if (state.smartContext.type === 'region') payload.region = state.smartContext.region;
      if (state.smartContext.type === 'text') payload.selectedText = state.smartContext.text;
    }
    if (el.chkByok.checked && el.inputByokKey.value.trim()) {
      payload.apiKey = el.inputByokKey.value.trim();
      payload.apiBase = el.inputByokUrl.value.trim();
      payload.model = el.inputByokModel.value.trim();
    }

    // Clear attached context once sent
    state.smartContext = null;
    updateSmartContextBar();

    try {
      const data = await apiJson('/api/smart/ask', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload),
        signal: state.smartAbort.signal
      });

      const asstDiv = document.createElement('div');
      asstDiv.className = 'msg-assistant';
      const steps = Array.isArray(data.activity) ? data.activity : [];
      const ms = data.elapsedMs !== undefined ? `${data.elapsedMs < 1 ? '<1' : Math.round(data.elapsedMs)} ms` : '';
      asstDiv.innerHTML = `
        <div class="msg-prose">${renderSmartMarkdown(data.answer, data.passages)}</div>
        <div class="msg-meta-row">
          <details class="msg-activity">
            <summary>${steps.length} steps${ms ? ' · ' + ms : ''}</summary>
            <ul>${steps.map(s => `<li>${escHtml(s)}</li>`).join('')}</ul>
          </details>
          <button class="msg-copy-btn">Copy</button>
        </div>
      `;
      asstDiv.querySelectorAll('.cite-pill').forEach(btn => {
        btn.addEventListener('click', () => {
          const target = Number(btn.dataset.citePage);
          jumpToPage(target, { recordReturn: true, pulse: true });
        });
      });
      asstDiv.querySelector('.msg-copy-btn').addEventListener('click', () => {
        navigator.clipboard.writeText(data.answer || '').then(() => toast('Answer copied'));
      });
      el.smartMessages.appendChild(asstDiv);
      el.smartBody.scrollTop = el.smartBody.scrollHeight;
    } catch (err) {
      if (err.name !== 'AbortError') {
        const errDiv = document.createElement('div');
        errDiv.className = 'msg-assistant';
        errDiv.innerHTML = `<p style="color:var(--danger)">${escHtml(err.message)}</p>`;
        el.smartMessages.appendChild(errDiv);
      }
    } finally {
      state.smartBusy = false;
      state.smartAbort = null;
      el.smartStatusPill.classList.add('hidden');
      el.iconSendArrow.classList.remove('hidden');
      el.iconSendStop.classList.add('hidden');
    }
  }

  /* ==================== Upload (Picker + Full-Window Drag & Drop) ==================== */
  async function uploadPdfFile(file) {
    if (!file || !file.name.toLowerCase().endsWith('.pdf')) {
      toast('Please choose a valid .pdf file');
      return;
    }
    toast(`Uploading ${file.name}…`);
    try {
      const buf = await file.arrayBuffer();
      const data = await apiJson(`/api/upload?name=${encodeURIComponent(file.name)}`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/pdf' },
        body: buf
      });
      await loadFileList();
      await openDocument(data.file || data.id, 0);
      toast(`Opened ${file.name}`);
    } catch (err) {
      toast(`Upload failed: ${err.message}`);
    }
  }

  function toggleViewMode() {
    if (state.pageCount > 500 && state.viewMode === 'single') {
      toast('Single-page mode stays active for massive documents');
      return;
    }
    state.viewMode = state.viewMode === 'scroll' ? 'single' : 'scroll';
    applyViewMode();
    if (state.viewMode === 'scroll') {
      buildScrollPages();
      scrollToPage(state.currentPage, false);
    } else {
      goToSinglePage(state.currentPage);
    }
    updateZoomUi();
  }

  /* ==================== Event Wiring ==================== */
  function wireEvents() {
    applyTheme(state.theme);
    setSidebarOpen(state.sidebarOpen);
    setTool('select');

    // Sidebar & tabs
    el.btnSidebar.addEventListener('click', () => setSidebarOpen(!state.sidebarOpen));
    el.btnCloseSidebar.addEventListener('click', () => setSidebarOpen(false));
    el.sidebarBackdrop.addEventListener('click', () => setSidebarOpen(false));
    document.querySelectorAll('.sidebar-tab').forEach(btn => {
      btn.addEventListener('click', () => setSidebarTab(btn.dataset.tab));
    });
    el.btnPaneAddNote.addEventListener('click', () => {
      if (isCompactSidebar()) setSidebarOpen(false);
      setTool('note');
    });

    // Topbar controls
    el.btnDocSwitcher.addEventListener('click', openCommandPalette);
    el.btnPrevPage.addEventListener('click', () => jumpToPage(state.currentPage - 1));
    el.btnNextPage.addEventListener('click', () => jumpToPage(state.currentPage + 1));
    el.mobPrev.addEventListener('click', () => jumpToPage(state.currentPage - 1));
    el.mobNext.addEventListener('click', () => jumpToPage(state.currentPage + 1));
    el.mobPagePill.addEventListener('click', openCommandPalette);

    el.pageJumpForm.addEventListener('submit', e => {
      e.preventDefault();
      const val = parseInt(el.inputPageNum.value.replace(/,/g, ''), 10);
      if (Number.isFinite(val)) jumpToPage(val - 1, { pulse: true });
      el.inputPageNum.blur();
    });

    el.btnZoomIn.addEventListener('click', () => adjustZoom(1.22));
    el.btnZoomOut.addEventListener('click', () => adjustZoom(1 / 1.22));
    el.btnZoomReset.addEventListener('click', toggleFitMode);
    el.mobZoom.addEventListener('click', toggleFitMode);
    el.btnViewMode.addEventListener('click', toggleViewMode);

    document.querySelectorAll('.tool-seg').forEach(b => {
      b.addEventListener('click', () => setTool(b.dataset.tool));
    });
    el.mobNote.addEventListener('click', () => setTool(state.tool === 'note' ? 'select' : 'note'));
    el.btnCancelMode.addEventListener('click', () => setTool('select'));

    el.btnTheme.addEventListener('click', cycleTheme);
    el.mobTheme.addEventListener('click', cycleTheme);
    el.btnZen.addEventListener('click', () => setZenMode(true));
    el.btnExitZen.addEventListener('click', () => setZenMode(false));
    el.btnSmartToggle.addEventListener('click', () => setSmartOpen(!state.smartOpen));

    // Find bar
    el.btnFind.addEventListener('click', () => {
      if (el.findBar.classList.contains('hidden')) openFindBar();
      else closeFindBar();
    });
    el.btnFindClose.addEventListener('click', closeFindBar);
    el.btnFindNext.addEventListener('click', () => navigateFindHit(state.findIdx + 1));
    el.btnFindPrev.addEventListener('click', () => navigateFindHit(state.findIdx - 1));
    el.inputFind.addEventListener('input', () => {
      clearTimeout(state.findTimer);
      state.findTimer = setTimeout(() => runFind(el.inputFind.value), 160);
    });
    el.inputFind.addEventListener('keydown', e => {
      if (e.key === 'Enter') {
        e.preventDefault();
        navigateFindHit(state.findIdx + (e.shiftKey ? -1 : 1));
      } else if (e.key === 'Escape') {
        closeFindBar();
      }
    });

    // Scroll tracking & Ctrl+Wheel zoom
    let scrollTick = null;
    el.scrollContainer.addEventListener('scroll', () => {
      hideSelectionPopover();
      if (!scrollTick) {
        scrollTick = requestAnimationFrame(() => {
          scrollTick = null;
          handleScrollTrack();
        });
      }
    }, { passive: true });

    el.stage.addEventListener('wheel', e => {
      if (e.ctrlKey || e.metaKey) {
        e.preventDefault();
        const factor = e.deltaY < 0 ? 1.16 : 1 / 1.16;
        const rect = el.singleContainer.getBoundingClientRect();
        adjustZoom(factor, e.clientX - rect.left, e.clientY - rect.top);
      } else if (state.viewMode === 'single') {
        e.preventDefault();
        if (e.shiftKey) {
          state.panX -= e.deltaY || e.deltaX;
          clampSinglePan();
          paintSingleCanvas();
          syncSingleOverlays();
          scheduleSingleTileFetch(false);
        } else {
          // Pro CAD / blueprint wheel-to-cursor zoom
          const mag = Math.min(3, Math.max(0.25, Math.abs(e.deltaY) / 100));
          const factor = e.deltaY < 0 ? Math.pow(1.22, mag) : 1 / Math.pow(1.22, mag);
          const rect = el.singleContainer.getBoundingClientRect();
          adjustZoom(factor, e.clientX - rect.left, e.clientY - rect.top);
        }
      }
    }, { passive: false });

    // Interactive Blueprint Mini-Map navigation (click & drag to fly across sheet)
    if (el.minimapBody) {
      let mmDrag = false;
      const moveFromMini = (e, immediate) => {
        const mr = el.minimapBody.getBoundingClientRect();
        const cx = clamp((e.clientX - mr.left) / Math.max(1, mr.width), 0, 1);
        const cy = clamp((e.clientY - mr.top) / Math.max(1, mr.height), 0, 1);
        const { baseW, baseH } = getSingleBaseSize();
        state.panX = (0.5 - cx) * baseW * state.zoom;
        state.panY = (0.5 - cy) * baseH * state.zoom;
        clampSinglePan();
        paintSingleCanvas();
        syncSingleOverlays();
        if (immediate) scheduleSingleTileFetch(false);
      };
      el.minimapBody.addEventListener('pointerdown', e => {
        e.stopPropagation();
        mmDrag = true;
        el.minimapBody.setPointerCapture(e.pointerId);
        moveFromMini(e, false);
      });
      el.minimapBody.addEventListener('pointermove', e => {
        if (!mmDrag) return;
        moveFromMini(e, false);
      });
      el.minimapBody.addEventListener('pointerup', e => {
        if (!mmDrag) return;
        mmDrag = false;
        moveFromMini(e, true);
      });
    }
    if (el.btnMinimapFit) {
      el.btnMinimapFit.addEventListener('click', () => flyToNormalized(0.5, 0.5, 1));
    }
    if (el.btnMinimapToggle) {
      el.btnMinimapToggle.addEventListener('click', () => {
        const c = el.minimap.classList.toggle('collapsed');
        el.btnMinimapToggle.textContent = c ? '+' : '−';
        el.btnMinimapToggle.title = c ? 'Expand mini-map' : 'Collapse mini-map';
      });
    }

    // Instant Multi-Page Scrubber Rail (smooth 1,000-page scrubbing with zero fetch storm)
    if (el.scrubberRail) {
      let scrubbing = false;
      let scrubTarget = 0;
      let scrubRaf = 0;
      const calcScrubPage = clientY => {
        const tr = el.scrubberTrack.getBoundingClientRect();
        const frac = clamp((clientY - tr.top) / Math.max(1, tr.height), 0, 1);
        return Math.round(frac * Math.max(0, state.pageCount - 1));
      };
      const previewScrub = p => {
        scrubTarget = p;
        updateScrubberUi(p);
        if (state.viewMode === 'scroll') {
          const item = state.scrollCards.get(p);
          if (item && !scrubRaf) {
            scrubRaf = requestAnimationFrame(() => {
              scrubRaf = 0;
              const it = state.scrollCards.get(scrubTarget);
              if (it) el.scrollContainer.scrollTop = Math.max(0, it.card.offsetTop - 20);
            });
          }
        }
      };
      el.scrubberRail.addEventListener('pointerdown', e => {
        e.stopPropagation();
        scrubbing = true;
        el.scrubberRail.classList.add('scrubbing');
        el.scrubberBubble.classList.remove('hidden');
        el.scrubberRail.setPointerCapture(e.pointerId);
        previewScrub(calcScrubPage(e.clientY));
      });
      el.scrubberRail.addEventListener('pointermove', e => {
        if (!scrubbing) return;
        previewScrub(calcScrubPage(e.clientY));
      });
      const finishScrub = () => {
        if (!scrubbing) return;
        scrubbing = false;
        el.scrubberRail.classList.remove('scrubbing');
        el.scrubberBubble.classList.add('hidden');
        jumpToPage(scrubTarget, { pulse: false });
      };
      el.scrubberRail.addEventListener('pointerup', finishScrub);
      el.scrubberRail.addEventListener('pointercancel', finishScrub);
    }

    window.__bestpdfCacheStats = () => {
      let liveCanvases = 0;
      let liveCanvasBytes = 0;
      state.scrollCards.forEach(it => {
        if (it.canvas) {
          liveCanvases++;
          liveCanvasBytes += it.canvas.width * it.canvas.height * 4;
        }
      });
      return {
        pageCount: state.pageCount,
        currentPage: state.currentPage + 1,
        viewMode: state.viewMode,
        liveCanvases,
        liveCanvasBytes,
        bitmapCacheEntries: state.bitmapCache.size,
        bitmapCacheBytes: state.bitmapCacheBytes || 0,
        bitmapCacheBudgetBytes: getBitmapCacheBudget(),
        textCacheEntries: state.textCache.size,
        annotCacheEntries: state.annotCache.size
      };
    };

    // Single-page canvas pan / crop / note / double-click zoom
    let spDrag = null;
    el.singleContainer.addEventListener('pointerdown', e => {
      if (state.tool === 'select' && state.zoom <= 1.05) return;
      const rect = el.singleContainer.getBoundingClientRect();
      const lx = e.clientX - rect.left;
      const ly = e.clientY - rect.top;
      if (state.tool === 'note') {
        const pr = getSinglePageRect();
        const nx = clamp((lx - pr.left) / pr.width, 0, 1);
        const ny = clamp((ly - pr.top) / pr.height, 0, 1);
        showAnnotCreatePopover(state.currentPage, { x0: nx, y0: ny, x1: clamp(nx + 0.03, 0, 1), y1: clamp(ny + 0.03, 0, 1) }, 'Text', e.clientX, e.clientY);
        return;
      }
      if (state.tool === 'crop' || state.tool === 'highlight') {
        spDrag = { kind: state.tool, x0: lx, y0: ly, x1: lx, y1: ly };
        const box = state.tool === 'crop' ? el.cropPreviewBox : el.dragRectBox;
        box.classList.remove('hidden');
        el.singleContainer.setPointerCapture(e.pointerId);
        return;
      }
      if (state.tool === 'pan' || state.zoom > 1.05) {
        spDrag = { kind: 'pan', startX: e.clientX, startY: e.clientY, pX: state.panX, pY: state.panY };
        el.stage.classList.add('dragging');
        el.singleContainer.setPointerCapture(e.pointerId);
      }
    });

    el.singleContainer.addEventListener('pointermove', e => {
      if (!spDrag) return;
      if (spDrag.kind === 'pan') {
        state.panX = spDrag.pX + (e.clientX - spDrag.startX);
        state.panY = spDrag.pY + (e.clientY - spDrag.startY);
        clampSinglePan();
        paintSingleCanvas();
        syncSingleOverlays();
        return;
      }
      const rect = el.singleContainer.getBoundingClientRect();
      spDrag.x1 = e.clientX - rect.left;
      spDrag.y1 = e.clientY - rect.top;
      const box = spDrag.kind === 'crop' ? el.cropPreviewBox : el.dragRectBox;
      box.style.left = `${Math.min(spDrag.x0, spDrag.x1)}px`;
      box.style.top = `${Math.min(spDrag.y0, spDrag.y1)}px`;
      box.style.width = `${Math.abs(spDrag.x1 - spDrag.x0)}px`;
      box.style.height = `${Math.abs(spDrag.y1 - spDrag.y0)}px`;
    });

    el.singleContainer.addEventListener('pointerup', () => {
      if (!spDrag) return;
      if (spDrag.kind === 'pan') {
        el.stage.classList.remove('dragging');
        spDrag = null;
        scheduleSingleTileFetch(false);
        return;
      }
      const box = spDrag.kind === 'crop' ? el.cropPreviewBox : el.dragRectBox;
      box.classList.add('hidden');
      const pr = getSinglePageRect();
      const x0 = clamp((Math.min(spDrag.x0, spDrag.x1) - pr.left) / pr.width, 0, 1);
      const y0 = clamp((Math.min(spDrag.y0, spDrag.y1) - pr.top) / pr.height, 0, 1);
      const x1 = clamp((Math.max(spDrag.x0, spDrag.x1) - pr.left) / pr.width, 0, 1);
      const y1 = clamp((Math.max(spDrag.y0, spDrag.y1) - pr.top) / pr.height, 0, 1);
      const kind = spDrag.kind;
      spDrag = null;
      if (x1 - x0 < 0.01 || y1 - y0 < 0.01) return;
      if (kind === 'crop') {
        state.smartContext = { type: 'region', page0: state.currentPage, region: { x0, y0, x1, y1 } };
        updateSmartContextBar();
        setTool('select');
        setSmartOpen(true);
        toast(`Region on p. ${state.currentPage + 1} attached`);
      } else {
        saveAnnotation(state.currentPage, { subtype: 'Highlight', author: 'You', contents: 'Highlighted area', x0, y0, x1, y1, color: ANNOT_PALETTE[0].rgb });
        setTool('select');
      }
    });

    el.singleContainer.addEventListener('dblclick', e => {
      const rect = el.singleContainer.getBoundingClientRect();
      if (state.zoom > 1.3) {
        state.fitMode = 'page';
        resizeSingleCanvas();
        updateZoomUi();
      } else {
        adjustZoom(2.2, e.clientX - rect.left, e.clientY - rect.top);
      }
    });

    // Text selection toolbar
    document.addEventListener('mouseup', () => setTimeout(handleTextSelectionEnd, 10));
    el.selBtnCopy.addEventListener('click', () => {
      if (!state.pendingSelection) return;
      navigator.clipboard.writeText(state.pendingSelection.text).then(() => toast('Copied to clipboard'));
      window.getSelection()?.removeAllRanges();
      hideSelectionPopover();
    });
    el.selPopover.querySelectorAll('.sel-dot').forEach(dot => {
      dot.addEventListener('click', () => {
        if (!state.pendingSelection) return;
        const { page0, text, rect } = state.pendingSelection;
        saveAnnotation(page0, { subtype: 'Highlight', author: 'You', contents: text, ...rect, color: hexToRgb01(dot.dataset.color) });
        window.getSelection()?.removeAllRanges();
        hideSelectionPopover();
      });
    });
    el.selBtnNote.addEventListener('click', e => {
      if (!state.pendingSelection) return;
      const { page0, text, rect } = state.pendingSelection;
      hideSelectionPopover();
      showAnnotCreatePopover(page0, rect, 'Text', e.clientX, e.clientY, `"${text.slice(0, 120)}"\n\n`);
    });
    el.selBtnAsk.addEventListener('click', () => {
      if (!state.pendingSelection) return;
      const { page0, text } = state.pendingSelection;
      state.smartContext = { type: 'text', page0, text };
      updateSmartContextBar();
      window.getSelection()?.removeAllRanges();
      hideSelectionPopover();
      setSmartOpen(true);
      el.inputSmartAsk.focus();
    });

    // Smart Panel controls
    el.btnSmartClose.addEventListener('click', () => setSmartOpen(false));
    el.btnSmartClear.addEventListener('click', () => {
      el.smartMessages.innerHTML = '';
      el.smartEmpty.classList.remove('hidden');
      state.returnPage0 = null;
      updateReturnPosBar();
      toast('Conversation cleared');
    });
    el.btnSmartSettings.addEventListener('click', () => el.smartSettingsDrawer.classList.toggle('hidden'));
    el.chkByok.addEventListener('change', () => {
      el.byokFields.classList.toggle('hidden', !el.chkByok.checked);
      localStorage.setItem('bestpdf_byok_on', el.chkByok.checked ? '1' : '0');
    });
    [
      [el.inputByokUrl, 'bestpdf_byok_url'],
      [el.inputByokModel, 'bestpdf_byok_model'],
      [el.inputByokKey, 'bestpdf_byok_key']
    ].forEach(([inp, key]) => {
      inp.value = localStorage.getItem(key) || '';
      inp.addEventListener('change', () => localStorage.setItem(key, inp.value));
    });
    if (localStorage.getItem('bestpdf_byok_on') === '1') {
      el.chkByok.checked = true;
      el.byokFields.classList.remove('hidden');
    }

    el.btnReturnPos.addEventListener('click', () => {
      if (state.returnPage0 !== null) {
        const p = state.returnPage0;
        state.returnPage0 = null;
        updateReturnPosBar();
        jumpToPage(p, { pulse: true });
      }
    });
    el.btnClearContext.addEventListener('click', () => {
      state.smartContext = null;
      updateSmartContextBar();
    });
    el.btnRegionCrop.addEventListener('click', () => setTool(state.tool === 'crop' ? 'select' : 'crop'));
    el.smartForm.addEventListener('submit', e => {
      e.preventDefault();
      askSmart(el.inputSmartAsk.value);
    });
    document.querySelectorAll('.smart-chip').forEach(chip => {
      chip.addEventListener('click', () => askSmart(chip.dataset.prompt || chip.textContent));
    });

    // Desktop Smart Split-Pane Resizer
    let resDrag = null;
    el.smartResizer.addEventListener('pointerdown', e => {
      resDrag = { startX: e.clientX, startW: el.smartPanel.offsetWidth };
      el.smartResizer.setPointerCapture(e.pointerId);
    });
    el.smartResizer.addEventListener('pointermove', e => {
      if (!resDrag) return;
      const w = clamp(resDrag.startW + (resDrag.startX - e.clientX), 310, 620);
      document.documentElement.style.setProperty('--smart-w', `${w}px`);
    });
    el.smartResizer.addEventListener('pointerup', () => {
      if (!resDrag) return;
      resDrag = null;
      if (state.viewMode === 'single') resizeSingleCanvas();
      else layoutScrollPages();
    });

    // Mobile Bottom-Sheet Drag Handle
    let shDrag = null;
    el.smartSheetHandle.addEventListener('pointerdown', e => {
      shDrag = { startY: e.clientY, startH: el.smartPanel.offsetHeight };
      el.smartSheetHandle.setPointerCapture(e.pointerId);
    });
    el.smartSheetHandle.addEventListener('pointermove', e => {
      if (!shDrag) return;
      const h = clamp(shDrag.startH + (shDrag.startY - e.clientY), 190, window.innerHeight * 0.78);
      document.documentElement.style.setProperty('--sheet-h', `${h}px`);
    });
    el.smartSheetHandle.addEventListener('pointerup', () => {
      if (!shDrag) return;
      if (el.smartPanel.offsetHeight < 210) setSmartOpen(false);
      shDrag = null;
      if (state.viewMode === 'single') resizeSingleCanvas();
      else layoutScrollPages();
    });

    // Command Palette events
    el.cmdBackdrop.addEventListener('click', e => {
      if (e.target === el.cmdBackdrop) closeCommandPalette();
    });
    el.cmdInput.addEventListener('input', () => renderCommandItems(el.cmdInput.value));
    el.cmdInput.addEventListener('keydown', e => {
      if (e.key === 'Escape') { closeCommandPalette(); return; }
      if (e.key === 'ArrowDown') {
        e.preventDefault();
        state.cmdActiveIdx = (state.cmdActiveIdx + 1) % Math.max(1, state.cmdItems.length);
        syncCmdActive();
      } else if (e.key === 'ArrowUp') {
        e.preventDefault();
        state.cmdActiveIdx = (state.cmdActiveIdx - 1 + state.cmdItems.length) % Math.max(1, state.cmdItems.length);
        syncCmdActive();
      } else if (e.key === 'Enter' && state.cmdItems[state.cmdActiveIdx]) {
        e.preventDefault();
        const item = state.cmdItems[state.cmdActiveIdx];
        closeCommandPalette();
        item.run();
      }
    });

    // Upload file input + Full-window Drag & Drop
    el.inputUploadPdf.addEventListener('change', () => {
      if (el.inputUploadPdf.files && el.inputUploadPdf.files[0]) {
        uploadPdfFile(el.inputUploadPdf.files[0]);
        el.inputUploadPdf.value = '';
      }
    });
    let dragDepth = 0;
    window.addEventListener('dragenter', e => {
      if (e.dataTransfer && Array.from(e.dataTransfer.types).includes('Files')) {
        dragDepth++;
        el.dropOverlay.classList.remove('hidden');
      }
    });
    window.addEventListener('dragover', e => { e.preventDefault(); });
    window.addEventListener('dragleave', () => {
      dragDepth = Math.max(0, dragDepth - 1);
      if (dragDepth === 0) el.dropOverlay.classList.add('hidden');
    });
    window.addEventListener('drop', e => {
      e.preventDefault();
      dragDepth = 0;
      el.dropOverlay.classList.add('hidden');
      if (e.dataTransfer && e.dataTransfer.files && e.dataTransfer.files[0]) {
        uploadPdfFile(e.dataTransfer.files[0]);
      }
    });

    // Global Keyboard Shortcuts
    window.addEventListener('keydown', e => {
      if ((e.ctrlKey || e.metaKey) && e.key.toLowerCase() === 'k') {
        e.preventDefault();
        state.cmdOpen ? closeCommandPalette() : openCommandPalette();
        return;
      }
      if ((e.ctrlKey || e.metaKey) && e.key.toLowerCase() === 'f') {
        e.preventDefault();
        openFindBar();
        return;
      }
      if (e.key === 'Escape') {
        if (state.cmdOpen) { closeCommandPalette(); return; }
        if (!el.findBar.classList.contains('hidden')) { closeFindBar(); return; }
        if (!el.annotPopover.classList.contains('hidden')) { hideAnnotPopover(); return; }
        if (state.tool !== 'select') { setTool('select'); return; }
        if (state.zenMode) { setZenMode(false); return; }
      }
      const tag = (document.activeElement && document.activeElement.tagName || '').toLowerCase();
      if (tag === 'input' || tag === 'textarea') return;

      if (e.key === '[') { setSidebarOpen(!state.sidebarOpen); }
      else if (e.key.toLowerCase() === 's') { setSmartOpen(!state.smartOpen); }
      else if (e.key.toLowerCase() === 't') { cycleTheme(); }
      else if (e.key.toLowerCase() === 'z') { setZenMode(!state.zenMode); }
      else if (e.key.toLowerCase() === 'v') { setTool('select'); }
      else if (e.key.toLowerCase() === 'h') { setTool('highlight'); }
      else if (e.key.toLowerCase() === 'n') { setTool('note'); }
      else if (e.key === '+' || e.key === '=') { adjustZoom(1.2); }
      else if (e.key === '-') { adjustZoom(1 / 1.2); }
      else if (e.key === '0') { toggleFitMode(); }
      else if (e.key === 'ArrowRight' || e.key === 'PageDown') {
        if (state.viewMode === 'single') { e.preventDefault(); jumpToPage(state.currentPage + 1); }
      } else if (e.key === 'ArrowLeft' || e.key === 'PageUp') {
        if (state.viewMode === 'single') { e.preventDefault(); jumpToPage(state.currentPage - 1); }
      }
    });

    // Window resize
    let resizeT = null;
    window.addEventListener('resize', () => {
      clearTimeout(resizeT);
      resizeT = setTimeout(() => {
        if (state.viewMode === 'single') resizeSingleCanvas();
        else layoutScrollPages();
      }, 90);
    });
  }

  /* ==================== Boot ==================== */
  async function boot() {
    wireEvents();
    await loadFileList();
    const params = new URLSearchParams(window.location.search);
    const reqFile = params.get('file');
    const reqPage = Math.max(0, (parseInt(params.get('page') || '1', 10) || 1) - 1);

    let initial = reqFile;
    if (!initial && state.files.length) {
      const pref = state.files.find(f => baseName(f.path || f.id || f.name) === 'philosophy_of_physics_sample.pdf') || state.files[0];
      initial = pref.path || pref.id || pref.file || pref.name;
    }
    if (initial) await openDocument(initial, reqPage);
  }

  boot();
})();
