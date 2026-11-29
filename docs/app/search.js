(() => {
    const input = document.querySelector('#search');
    const search = input.closest('.search');
    const results = document.querySelector('#results');
    const status = document.querySelector('#search-status');
    const matches = document.querySelector('#matches');
    const handbook = document.querySelector('#handbook');
    const navLinks = document.querySelectorAll('nav a');
    const normalize = text => text.trim().replace(/\s+/g, ' ');
    const index = Array.from(handbook.querySelectorAll('article'), article => {
        const heading = article.querySelector('h2');
        const title = normalize(heading.firstChild.textContent);
        const passages = Array.from(article.querySelectorAll(
            'h3, p, li, pre, tr'
        ), element => {
            const text = normalize(element.textContent);
            return { text, lower: text.toLowerCase() };
        });
        return {
            id: article.id,
            title,
            titleLower: title.toLowerCase(),
            group: article.dataset.chapter,
            passages,
        };
    });

    function searchDocs() {
        const query = normalize(input.value).toLowerCase();
        matches.replaceChildren();
        status.textContent = '';
        results.hidden = !query;
        handbook.hidden = Boolean(query);
        if (!query) return;

        const terms = [...new Set(query.split(' '))];
        const hits = [];
        for (const entry of index) {
            let score = 0;
            let best = null;
            let bestCount = 0;
            const found = new Set(terms.filter(term => entry.titleLower.includes(term)));
            score += found.size * 10;
            if (entry.titleLower.includes(query)) score += 15;
            for (const passage of entry.passages) {
                const contained = terms.filter(term => passage.lower.includes(term));
                for (const term of contained) found.add(term);
                if (contained.length > bestCount) {
                    best = passage;
                    bestCount = contained.length;
                }
            }
            if (found.size === terms.length) hits.push({ entry, score: score + bestCount, best });
        }
        hits.sort((a, b) => b.score - a.score);
        status.textContent = hits.length
            ? `${hits.length} ${hits.length === 1 ? 'chapter' : 'chapters'} found`
            : 'No matching chapters. Try another term.';
        for (const { entry, best } of hits) {
            const item = document.createElement('li');
            const link = document.createElement('a');
            link.href = '#' + entry.id;
            link.textContent = entry.title;
            const snippet = document.createElement('p');
            const text = best?.text ?? entry.group;
            const position = best ? Math.min(...terms
                .map(term => best.lower.indexOf(term)).filter(offset => offset >= 0)) : 0;
            const start = Math.max(0, position - 45);
            const end = start + 180;
            snippet.textContent = (start > 0 ? '…' : '') + text.slice(start, end)
                + (end < text.length ? '…' : '');
            item.append(link, snippet);
            matches.append(item);
        }
    }

    function showChapter(hash) {
        input.value = '';
        searchDocs();
        if (!hash || hash === '#main') {
            document.querySelector('main').focus();
            document.querySelector('main').scrollIntoView();
            return;
        }
        const chapter = document.getElementById(hash.slice(1));
        if (chapter) {
            chapter.setAttribute('tabindex', '-1');
            chapter.focus({ preventScroll: true });
            chapter.scrollIntoView();
        }
    }

    function updateCurrentChapter() {
        const target = document.getElementById(location.hash.slice(1));
        const chapter = target?.closest('article');
        for (const link of navLinks) {
            if (chapter && link.hash === '#' + chapter.id) link.setAttribute('aria-current', 'location');
            else link.removeAttribute('aria-current');
        }
    }

    input.addEventListener('input', searchDocs);
    document.addEventListener('click', event => {
        const link = event.target.closest('a[href^="#"]');
        if (!results.hidden && link) showChapter(link.hash);
    });
    document.addEventListener('keydown', event => {
        if (event.key === '/' && !event.ctrlKey && !event.metaKey && !event.altKey
            && !event.target.closest('input, textarea, [contenteditable]')) {
            event.preventDefault();
            input.focus();
        }
        if (event.key === 'Escape' && (!results.hidden || document.activeElement === input)) {
            showChapter(location.hash);
        }
    });
    window.addEventListener('hashchange', () => {
        if (!results.hidden) showChapter(location.hash);
        updateCurrentChapter();
    });
    search.hidden = false;
    updateCurrentChapter();
})();
