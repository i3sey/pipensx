// The hash tracks the four main steps. Local choices survive Back and language changes.
function initStartGuide() {
  const root = document.querySelector('.start-guide');
  const pages = [...root.querySelectorAll('.start-page')];
  const home = root.querySelector('.start-home').href;
  const back = root.querySelector('.start-back');
  const next = root.querySelector('.start-next');
  const count = root.querySelector('.start-count');

  root.querySelectorAll('.start-options').forEach(group => {
    const buttons = [...group.querySelectorAll('button')];
    buttons.forEach(button => {
      button.addEventListener('click', () => {
        for (const option of buttons) {
          option.setAttribute('aria-pressed', option === button);
          document.getElementById(option.getAttribute('aria-controls')).hidden = option !== button;
        }
      });
    });
  });

  const providers = root.querySelector('.start-providers');
  const direct = providers.querySelector('[aria-controls="start-providers-0"]');
  const https = providers.querySelector('[aria-controls="start-providers-1"]');
  const server = providers.querySelector('[aria-controls="start-providers-3"]');
  root.querySelector('.start-network').addEventListener('click', event => {
    const choice = event.target.closest('button');
    if (!choice) return;
    const allowed = choice.getAttribute('aria-controls') === 'network-allowed';
    direct.hidden = !allowed;
    server.hidden = !allowed;
    (allowed ? direct : https).click();
  });

  function render() {
    const route = location.hash.match(/^#start(?:\/([1-4]))?$/);
    const step = Number(route?.[1] || 1);
    const lang = i18n[document.documentElement.lang];
    root.hidden = !route;
    if (!route) return;

    count.textContent = lang.startCount.replace('%', step);
    root.querySelector('progress').value = step;
    pages.forEach((page, index) => page.hidden = index !== step - 1);
    back.hidden = step === 1;
    back.href = step <= 2 ? '#start' : '#start/' + (step - 1);
    next.href = step === pages.length ? home : '#start/' + (step + 1);
    next.textContent = step === pages.length ? lang.startDone : lang.startNext;
  }

  window.addEventListener('hashchange', () => {
    render();
    if (!root.hidden) {
      window.scrollTo({ top: 0, behavior: 'instant' });
      root.querySelector('.start-page:not([hidden]) h2').focus({ preventScroll: true });
    }
  });
  render();
  return render;
}
