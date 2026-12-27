const fs = require('node:fs');
const path = require('node:path');
const {launch, SOFTWARE_RENDERER} = require('./chrome_test_browser.cjs');

(async () => {
    const receipt = process.argv[2];
    if (!receipt || fs.existsSync(receipt)) throw new Error('Expected new receipt path');
    const output = receipt.replace(/\.json$/, '') + '-captures';
    fs.mkdirSync(output, {recursive: true});
    const browser = await launch({args: SOFTWARE_RENDERER, headless: true});
    try {
        const page = await browser.newPage();
        await page.setViewport({width: 200, height: 120, deviceScaleFactor: 1});
        const rows = [];
        for (const [name, extra, html, expected] of [
            ['overlap', '#a,#b{background:black}#b{left:60px}', '<div id=a></div><div id=b></div>', [128,0,0,255]],
            ['nested', '#a{opacity:.5;background:black}', '<div id=a></div>', [191,0,0,255]],
            ['descendant-backdrop', '#a{backdrop-filter:brightness(0)}', '<div id=a></div>', [255,0,0,255]],
            ['own-backdrop', '#parent{backdrop-filter:brightness(0)}', '', [128,0,0,255]],
            ['own-backdrop-opaque-fill', '#parent{backdrop-filter:brightness(0);background:blue}', '', [128,0,128,255]],
            ['local-backdrop', '#parent{background:blue}#a{backdrop-filter:brightness(0)}', '<div id=a></div>', [128,0,0,255]],
            ['nested-own-backdrop', '#a{opacity:.5;backdrop-filter:brightness(0)}', '<div id=a></div>', [255,0,0,255]],
        ]) {
            const css = `html,body{margin:0;width:100%;height:100%;background:red}
                #parent{position:absolute;inset:0;opacity:.5}
                #a,#b{position:absolute;left:40px;top:20px;width:80px;height:60px}${extra}`;
            const document = `<body><div id=parent>${html}</div></body>`;
            fs.writeFileSync(path.join(output, `${name}.css`), css);
            fs.writeFileSync(path.join(output, `${name}.html`), document);
            await page.setContent(`<style>${css}</style>${document}`);
            const png = await page.screenshot({path: path.join(output, `${name}.png`)});
            const pixel = await page.evaluate(async data => {
                const image = new Image(); image.src = 'data:image/png;base64,' + data; await image.decode();
                const canvas = document.createElement('canvas'); canvas.width=200; canvas.height=120;
                const context=canvas.getContext('2d'); context.drawImage(image,0,0);
                return Array.from(context.getImageData(80,50,1,1).data);
            }, Buffer.from(png).toString('base64'));
            rows.push({name, expected, pixel, passed: pixel.every((v,i)=>Math.abs(v-expected[i])<=1)});
        }
        fs.writeFileSync(receipt, JSON.stringify({browser:await browser.version(), rows},null,2));
        console.log(rows.map(r=>`${r.passed?'PASS':'FAIL'} ${r.name}: ${r.pixel}`).join('\n'));
        if(rows.some(r=>!r.passed)) process.exitCode=1;
    } finally { await browser.close(); }
})().catch(error=>{console.error(error);process.exitCode=1;});
