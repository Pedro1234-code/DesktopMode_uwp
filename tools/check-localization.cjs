// Run with node tools/check-localization.cjs. No UWP build or network required.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const root = path.resolve(__dirname, '../factoryos-10x-shell');
const dir = path.join(root, 'Localization');
const codes = 'en es de ja fr pt ru it nl pl tr id zh fa cs vi ko ar uk hu sv ro el da fi he sk th bg nb'.split(' ');
const catalogs = codes.map(() => ({}));
const setup = codes.map(() => ({}));
for (const file of fs.readdirSync(dir).filter(f => f.endsWith('.tsv'))) {
    const rows = fs.readFileSync(path.join(dir, file), 'utf8').trimEnd().split(/\r?\n/);
    assert.deepEqual(rows.shift().split('\t'), codes);
    for (const row of rows) {
        const values = row.split('\t');
        assert.equal(values.length, codes.length, file + ' ' + values[0]);
        values.forEach((v, i) => {
            assert.ok(v.trim(), file + ' ' + codes[i] + ' ' + values[0]);
            assert.ok(!Object.hasOwn(catalogs[i], values[0]), 'duplicate key ' + values[0]);
            const slots = s => (s.match(/\{\d+[^}]*\}/g) || []).sort();
            assert.deepEqual(slots(v), slots(values[0]), v);
            catalogs[i][values[0]] = v;
            if (file.startsWith('Setup')) setup[i][values[0]] = v;
        });
    }
}
let references = 0;
for (const folder of ['', 'Controls', 'Views', 'Localization', 'Services']) {
    for (const file of fs.readdirSync(path.join(root, folder), { recursive: folder === 'Services' }).filter(f => /\.(xaml|cs)$/.test(f))) {
        const source = fs.readFileSync(path.join(root, folder, file), 'utf8');
        const check = key => {
            assert.ok(Object.hasOwn(catalogs[0], key), file + ' missing translation ' + key);
            references++;
        };
        if (file.endsWith('.xaml')) {
            if (source.includes('{i18n:Translate')) assert.match(source, /xmlns:i18n="using:factoryos_10x_shell"/);
            assert.doesNotMatch(source, /(?:Tag|x:Name|x:Key|Click|CommandParameter)="\{i18n:Translate/, file);
            for (const [, key] of source.matchAll(/\{i18n:Translate Text='([^']+)'\}/g))
                check(key.replaceAll('&amp;', '&').replaceAll('&lt;', '<').replaceAll('&gt;', '>'));
        } else {
            assert.doesNotMatch(source, /const string \w+\s*=\s*ShellText\./, file);
            for (const [, key] of source.matchAll(/ShellText\.(?:Get|Format)\("([^"]+)"/g)) check(key);
        }
    }
}
console.log(references + ' literal UI references checked');
const script = new vm.Script(fs.readFileSync(path.join(root, 'Oobe/setup.js'), 'utf8'));
function scenario(code, dictionary, preview) {
    let model;
    const messages = [];
    const observable = value => function(next) {
        if (arguments.length) value = next;
        return value;
    };
    const input = { value: '', focus() {} };
    const elem = { classList: {add(){}, remove(){}}, style: {}, querySelector() { return elem; },
        focus(){}, getBoundingClientRect(){}, setAttribute(){}, removeAttribute(){} };
    const document = { documentElement: {}, addEventListener(){}, querySelector(){return elem;},
        getElementById(id) { return id === 'accountInput' ? (model?.accountField() ? input : null) : elem; } };
    const window = { external: { notify(msg) { messages.push(msg); } } };
    const ko = {observable, observableArray:observable, components:{register(){}}, applyBindings(m){model=m;}};
    script.runInNewContext({window,document,ko,location:{search:'?initial=121'+(preview?'&preview=1':'')},
        setTimeout(fn, time) { if (time !== 3000) fn(); }});
    assert.deepEqual(messages, ['localize']);
    window.startSetup(code, ['ar','fa','he'].includes(code)?'rtl':'ltr', JSON.stringify(dictionary));
    assert.equal(document.documentElement.lang, code);
    const texts = new Set(Object.values(dictionary));
    function page() {
        for (const text of [model.title(),model.subtitle(),model.nextText(),model.accountField(),model.accountError()])
            if (text) assert.ok(texts.has(text), code + ' missing ' + text);
    }
    function next(){page(); model.next();}
    next(); next(); next();
    next();
    assert.equal(model.accountError(), dictionary['Enter a name.']);
    input.value = 'Test';
    next();
    input.value = preview ? '' : 'abc';
    next();
    if (!preview) {
        input.value = 'wrong';
        next();
        assert.equal(model.accountError(), dictionary['The passwords do not match.']);
        input.value = 'abc';
        next();
    }
    assert.deepEqual(JSON.parse(messages.at(-1).slice(8)), {name:'Test', password:preview?'':'abc'});
    window.accountResult('ok');
    next();
    assert.equal(model.selectedItem().displayName, dictionary.Dark);
    next();
    assert.equal(model.selectedItem().displayName, dictionary.Left);
    next(); next(); next();
    assert.equal(messages.at(-1), 'done|10X|Dark|Left');
}
codes.forEach((code,i) => [true,false].forEach(preview=>scenario(code,setup[i],preview)));
console.log(Object.keys(catalogs[0]).length, 'keys,', codes.length, 'languages, 60 simulated setup flows passed');
