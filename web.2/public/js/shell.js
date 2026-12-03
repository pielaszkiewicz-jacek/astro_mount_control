/**
 * TailAdmin shell glue for web.2.
 *
 * The original application components/manage their own tabs and state. This
 * file only adds the responsive sidebar behaviour and keeps the TailAdmin
 * header breadcrumb in sync with the active legacy tab.
 */
(function () {
  'use strict';

  function refreshBreadcrumb() {
    const active = document.querySelector('.tab-btn.active .tab-label');
    const title = document.getElementById('page-title');
    if (title && active) title.textContent = active.textContent;
    const subtitle = document.getElementById('page-subtitle');
    if (subtitle) subtitle.textContent = '';
  }

  function init() {
    const toggle = document.getElementById('sidebar-toggle');
    if (toggle) {
      toggle.addEventListener('click', function () {
        if (window.innerWidth < 1024) {
          document.body.classList.toggle('sidebar-open');
        }
      });
    }

    document.getElementById('sidebar-close')?.addEventListener('click', function () {
      document.body.classList.remove('sidebar-open');
    });
    document.getElementById('sidebar-backdrop')?.addEventListener('click', function () {
      document.body.classList.remove('sidebar-open');
    });

    document.querySelectorAll('.tab-btn').forEach(function (btn) {
      btn.addEventListener('click', function () {
        const label = btn.querySelector('.tab-label');
        const title = document.getElementById('page-title');
        if (title && label) title.textContent = label.textContent;
        if (window.innerWidth < 1024) document.body.classList.remove('sidebar-open');
      });
    });

    document.addEventListener('i18n:applied', refreshBreadcrumb);
    refreshBreadcrumb();
  }

  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', init);
  } else {
    setTimeout(init, 0);
  }
})();
