(() => {
    const root = document.documentElement;
    const systemTheme = window.matchMedia('(prefers-color-scheme: dark)');
    const storageKey = 'maindo-docs-theme';

    try {
        const savedTheme = localStorage.getItem(storageKey);
        if (savedTheme === 'dark' || savedTheme === 'light') root.dataset.theme = savedTheme;
    } catch {
        // Storage can be unavailable when the handbook is opened as a local file.
    }

    document.addEventListener('DOMContentLoaded', () => {
        const control = document.querySelector('#dark-mode');

        function syncSwitch() {
            control.checked = root.dataset.theme
                ? root.dataset.theme === 'dark'
                : systemTheme.matches;
        }

        control.addEventListener('change', () => {
            root.dataset.theme = control.checked ? 'dark' : 'light';
            try {
                localStorage.setItem(storageKey, root.dataset.theme);
            } catch {
                // The selection still applies to the current page.
            }
        });

        syncSwitch();
        systemTheme.addEventListener('change', syncSwitch);
        control.closest('label').hidden = false;
    });
})();
