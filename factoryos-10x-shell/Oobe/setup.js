(function () {
    'use strict';
    var strings = {};
    function t(source) {
        return Object.prototype.hasOwnProperty.call(strings, source) ? strings[source] : source;
    }
    var languages, languageTimer;
    var pages = [
        ['region', 'Which language would you like to use?', '', []],
        ['region', 'Is this the right country or region?', 'Region setup is coming soon. Desktop Mode uses your console settings.'],
        ['keyboard', 'Is this the right keyboard layout?', 'Keyboard setup is coming soon. Your current layout will stay in use.'],
        ['wifi', 'Let’s connect you to a network', 'Open network settings to choose a connection, then return here to continue.'],
        ['localaccount', 'Who’s going to use Desktop Mode?', /[?&]preview=1/.test(location.search) ? 'Setup preview. This profile won’t be saved.' : 'Create a local profile for Desktop Mode on this device.', null, 'Name'],
        ['localaccount', 'Create a password', 'Choose a password for your Desktop Mode profile, or leave this blank to continue without one.', null, 'Password'],
        ['localaccount', 'Confirm your password', 'Enter your Desktop Mode password again.', null, 'Confirm password'],
        ['localaccount', 'Choose your desktop', 'You can change your theme later in Settings.', ['Windows 11', 'Windows 10X']],
        ['privacysettings', 'Choose your color mode', 'System follows the appearance of your device.', ['System', 'Light', 'Dark']],
        ['updateSettings', 'Where should your taskbar icons appear?', 'Choose how to align Start and your apps.', ['Center', 'Left']],
        ['loopback', 'Set up loopback access', 'App Installer and Microsoft Store need loopback access to install apps through Xbox Device Portal. Scan the code with your phone and follow the instructions. Repeat the setup after each Xbox reboot. You can also do this later.'],
        ['zdp', 'You’re ready to go', 'Your desktop is ready. You can change these choices in Settings.']
    ];
    var i = 0, answers = {}, animation, selected = ko.observable();
    var initial = /^\?initial=([01])([012])([01])(?:&|$)/.exec(location.search);
    if (initial) {
        for (var j = 1; j <= 3; ++j) answers[j + 6] = pages[j + 6][3][Number(initial[j])];
    }
    function choose(item) { selected(item); answers[i] = item.value; }
    var guide = document.getElementById('loopback');
    var canvas = guide.querySelector('canvas');
    window.showLoopback = function (bits, url) {
        var label = guide.querySelector('span');
        label.textContent = url;
        var size = Math.sqrt(bits.length);
        if (!size || size !== Math.floor(size)) return;
        canvas.width = canvas.height = size * 6;
        var ctx = canvas.getContext('2d');
        ctx.fillStyle = 'white';
        ctx.fillRect(0, 0, canvas.width, canvas.height);
        ctx.fillStyle = 'black';
        for (var k = 0; k < bits.length; k++) {
            if (bits[k] === '1') ctx.fillRect(k % size * 6, Math.floor(k / size) * 6, 6, 6);
        }
        canvas.hidden = false;
        label.textContent = t('Scan this on your phone for the instructions');
    };
    var view = document.getElementById('_view'), busy = false;
    var networkType = ko.observable(null), networkName = ko.observable('');
    window.showNetwork = function (type, name) {
        var hadFocus = document.activeElement.id === 'connections';
        networkName(name || type);
        networkType(type);
        if (vm.networkPage()) {
            vm.subtitle(type ? '' : t(pages[i][2]));
            if (hadFocus && type) document.getElementById('next').focus();
        }
    };
    var accountName = '', password = '', saving = false;
    function revealLanguage(row) {
        if (i !== 0 || !row || row.getAttribute('role') !== 'option') return;
        var scroll = view.querySelector('.scroll-view');
        if (!scroll || !scroll.contains(row)) return;
        var bounds = scroll.getBoundingClientRect(), rect = row.getBoundingClientRect();
        if (rect.top < bounds.top + 3) scroll.scrollTop -= bounds.top + 3 - rect.top;
        else if (rect.bottom > bounds.bottom - 3) scroll.scrollTop += rect.bottom - bounds.bottom + 3;
    }
    view.addEventListener('focusin', function (event) { revealLanguage(event.target); });
    function show(keepGraphic) {
        view.classList.toggle('language-page', i === 0);
        var page = pages[i], items = (page[3] || []).map(function (name) { return { value: name, displayName: i === 0 ? languages[name] : t(name) }; });
        vm.accountError(t(''));
        vm.accountType(page[4] === 'Name' ? 'text' : 'password');
        vm.accountField(t(page[4] || ''));
        var input = document.getElementById('accountInput');
        if (input) input.value = page[4] === 'Name' ? accountName : '';
        vm.title(t(page[1]));
        vm.subtitle(t(page[2]));
        vm.networkPage(page[0] === 'wifi');
        if (vm.networkPage()) {
            if (networkType() !== '') vm.subtitle('');
            window.external.notify('networkStatus');
        }
        vm.items(items);
        selected(items.filter(function (item) { return item.value === answers[i]; })[0] || items[0]);
        vm.nextText(t(i === pages.length - 1 ? 'Get started' : items.length || vm.networkPage() ? 'Next' : 'Skip for now'));
        if (page[4]) vm.nextText(t('Next'));
        vm.canBack(i > 0);
        if (!keepGraphic && animation) { animation.destroy(); animation = null; }
        var loopback = page[0] === 'loopback';
        guide.hidden = !loopback;
        document.getElementById('animation').style.display = loopback ? 'none' : '';
        if (loopback) {
            vm.nextText(t('Continue'));
            if (canvas.hidden) window.external.notify('loopback');
        } else if (!keepGraphic) try {
            animation = bodymovin.loadAnimation({container: document.getElementById('animation'),
                renderer: 'svg', loop: false, autoplay: false,
                animationData: JSON.parse(JSON.stringify(window.art[page[0]]))});
            var current = animation;
            current.addEventListener('DOMLoaded', function () {
                if (current === animation && current.isPaused) current.playSegments([0, 120], true);
            });
        } catch (err) { animation = null; }
        setTimeout(function () {
            var el = input || document.getElementById('connections') || document.querySelector('.list-item.selected') || document.getElementById('next');
            if (el) {
                el.focus();
                revealLanguage(el);
            }
        }, 30);
    }
    function navigate(target) {
        if (busy || saving) return;
        busy = true;
        if (pages[target][0] === pages[i][0]) {
            view.classList.add('progress');
            setTimeout(function () {
                i = target;
                show(true);
                view.classList.remove('progress');
                setTimeout(function () { busy = false; }, 167);
            }, 167);
            return;
        }
        view.classList.add('busy');
        view.setAttribute('aria-busy', 'true');
        // Commit the initial opacity before starting the WinJS cross-fade.
        view.querySelector('oobe-light-progress').getBoundingClientRect();
        view.classList.add('progress');
        if (animation) {
            // Start immediately even when Next interrupts the entry segment.
            animation.loop = false;
            animation.playSegments([180, 210], true);
        }
        // CloudExperienceHost waits for the 30-frame exit at 60 fps.
        setTimeout(function () {
            i = target;
            show();
            view.classList.remove('progress');
            setTimeout(function () {
                view.classList.remove('busy');
                view.removeAttribute('aria-busy');
                busy = false;
            }, 167);
        }, 500);
    }
    function saveAccount() {
        saving = true;
        vm.nextText(t('Creating…'));
        window.external.notify('account|' + JSON.stringify({name: accountName, password: password}));
    }
    window.accountResult = function (result) {
        if (!saving) return;
        saving = false;
        vm.nextText(t('Next'));
        if (result === 'ok') {
            password = '';
            navigate(7); // Choose your desktop, with or without password confirmation.
        } else vm.accountError(t('Could not create your profile. Try again.'));
    };
    function next() {
        if (busy || saving) return;
        var input = document.getElementById('accountInput');
        if (input) {
            if (pages[i][4] === 'Name') {
                accountName = input.value.trim();
                if (!accountName) return vm.accountError(t('Enter a name.'));
            } else if (pages[i][4] === 'Password') {
                password = input.value;
                if (!password) return saveAccount();
            } else {
                if (input.value !== password) return vm.accountError(t('The passwords do not match.'));
                return saveAccount();
            }
            input.value = '';
        }
        if (selected()) choose(selected());
        if (i === 0) {
            saving = true;
            languageTimer = setTimeout(function () { saving = false; }, 4000);
            window.external.notify('language|' + answers[0]);
            return;
        }
        if (i < pages.length - 1) { navigate(i + 1); return; }
        window.external.notify(['done', answers[7] === 'Windows 10X' ? '10X' : '11', answers[8], answers[9]].join('|'));
    }
    function back() {
        if (!i || busy || saving) return;
        var input = document.getElementById('accountInput');
        if (input) input.value = '';
        password = '';
        navigate(i === 7 ? 5 : i - 1);
    }
    var vm = {
        showGamepadLegend: false, gamepadButtonAAccName: 'Select', gamepadButtonAText: 'Select',
        gamepadButtonBAccName: 'Back', gamepadButtonBText: ko.observable('Back'), showGamepadBButton: false, showLightFooter: false,
        title: ko.observable(), subtitle: ko.observable(), items: ko.observableArray(),
        networkPage: ko.observable(false), connectedLabel: ko.observable(), loadLabel: ko.observable(),
        accountField: ko.observable(''), accountType: ko.observable('text'), accountError: ko.observable(''),
        networkType: networkType, networkName: networkName,
        loadConnections: function () {
            if (!busy && vm.networkPage() && networkType() === '') window.external.notify('network');
        },
        selectedItem: selected, listAccessibleName: 'Options', nextText: ko.observable(),
        canBack: ko.observable(false), back: back, next: next, pageDefaultAction: next,
        onFooterKeyDown: function () { return true; }, flexEndButtons: [], supportClickableTitle: false
    };
    function register(name, model) {
        ko.components.register('oobe-' + name, {template: {element: name}, viewModel: {createViewModel: model}});
    }
    register('header', function (p) { p.subtitle = vm.subtitle; p.onHeaderClickHandler = function () {}; return p; });
    register('listview', function (p) {
        p.selectedItem = ko.pureComputed({ read: selected, write: choose });
        p.selectionFollowsFocus = true;
        p.itemLangValues = null;
        p.onListFocus = p.onListFocusIn = p.onListFocusOut = p.onItemKeyUp = p.onItemKeyDown = function () { return true; };
        return p;
    });
    register('button', function () {
        return {buttonText: vm.nextText, buttonType: 'button', accessKey: '', autoFocus: false, id: 'next',
            isPrimaryButton: true, buttonClickHandler: next, disableControl: false, isVisible: true};
    });
    ko.components.register('oobe-footer', {template: '<button class="win-button button_secondary" data-bind="visible:canBack,click:back,text:gamepadButtonBText"></button><oobe-button></oobe-button>',
        viewModel: {createViewModel: function () { return vm; }}});
    document.addEventListener('pointerdown', function () {
        document.documentElement.setAttribute('focus-visible', 'false');
    }, true);
    document.addEventListener('keydown', function (event) {
        if (busy || saving) { event.preventDefault(); return; }
        document.documentElement.setAttribute('focus-visible', 'true');
        var code = event.keyCode;
        if (i === 0 && vm.items().length && [38,40,203,204,211,212,33,34,36,35].indexOf(code) >= 0) {
            var rows = view.querySelectorAll('.list-item[role="option"]');
            if (!rows.length) return;
            var up = code === 38 || code === 203 || code === 211 || code === 33;
            var step = 1;
            if (code === 33 || code === 34)
                step = Math.max(1, Math.floor(view.querySelector('.scroll-view').clientHeight / (rows[0].offsetHeight + 3)));
            var pos = vm.items().indexOf(selected());
            if (code === 36) pos = 0;
            else if (code === 35) pos = rows.length - 1;
            else if (event.target.id !== 'next') pos += up ? -step : step;
            else if (!up) pos = rows.length;
            var target = pos >= rows.length && !up && step === 1 && code !== 35
                ? document.getElementById('next') : rows[Math.max(0, Math.min(pos, rows.length - 1))];
            event.preventDefault();
            if (target) {
                target.focus();
                revealLanguage(target);
            }
            return;
        }
        if (event.target.id === 'accountInput' && code === 195) return;
        if (code === 27 || code === 196 || code === 195 || (code === 13 && event.target.tagName !== 'BUTTON')) {
            // Synthetic clicks don't enter the browser's :active state.
            var button = code === 27 || code === 196 ? document.querySelector('oobe-footer .button_secondary') :
                event.target.tagName === 'BUTTON' ? event.target : document.getElementById('next');
            if (!event.repeat && button && button.offsetWidth && !button.disabled) {
                button.classList.add('key-pressed');
                setTimeout(function () { button.classList.remove('key-pressed'); }, 100);
                button.click();
            }
        } else if (vm.networkPage() && networkType() === '' && [38,40,203,204].indexOf(code) >= 0) {
            document.getElementById(code === 38 || code === 203 ? 'connections' : 'next').focus();
        } else if ([38,40,203,204].indexOf(code) >= 0 && vm.items().length) {
            var index = vm.items().indexOf(selected()) + (code === 38 || code === 203 ? -1 : 1);
            var el = document.querySelectorAll('.list-item')[index] || document.getElementById('next');
            if (el) el.focus();
        } else return;
        event.preventDefault();
    });
    var started = false;
    function localize(language, direction, catalog) {
        strings = JSON.parse(catalog);

        document.documentElement.lang = language;
        document.documentElement.dir = direction;
        document.title = t('Desktop Mode setup');
        canvas.setAttribute('aria-label', t('QR code for loopback instructions'));
        vm.connectedLabel(t('Connected'));
        vm.loadLabel(t('Load connections'));
        vm.gamepadButtonAAccName = vm.gamepadButtonAText = t('Select');
        vm.gamepadButtonBText(t('Back')); vm.gamepadButtonBAccName = t('Back');
        vm.listAccessibleName = t('Options');
    }
    window.languageApplied = function (language, direction, catalog) {
        if (i !== 0 || !saving) return;
        localize(language, direction, catalog);
        clearTimeout(languageTimer);
        saving = false;
        navigate(1);
    };
    window.startSetup = function (language, direction, catalog, choices, code) {
        if (started) return;
        languages = JSON.parse(choices || '{"en":"English"}');
        pages[0][3] = Object.keys(languages).sort(function (a, b) {
            return languages[a].localeCompare(languages[b]);
        });
        answers[0] = code || 'en';
        localize(language, direction, catalog);
        started = true;
        ko.applyBindings(vm);
        document.querySelector('.Container').classList.add('intro');
        show();
        window.external.notify('ready');
    };
    window.external.notify('localize');
    setTimeout(function () { window.startSetup('en', 'ltr', '{}'); }, 3000);
}());
