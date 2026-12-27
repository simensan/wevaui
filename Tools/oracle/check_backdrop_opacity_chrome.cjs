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
        await page.setViewport({width: 200, height: 100, deviceScaleFactor: 1});
        const rows = [];
        for (const [name, opacity, parent, filter, expectedRed] of [
            ['zero', 0, 1, 'brightness(0)', 255],
            ['quarter', 0.25, 1, 'brightness(0)', 191],
            ['half', 0.5, 1, 'brightness(0)', 128],
            ['full', 1, 1, 'brightness(0)', 0],
            // Documents the separate, unsupported isolated-backdrop-root case.
            ['nested-half', 1, 0.5, 'brightness(0)', 255],
            ['filter-half', 1, 1, 'brightness(0) opacity(0.5)', 128],
            ['combined-quarter', 0.5, 1, 'brightness(0) opacity(0.5)', 192],
        ]) {
            const css = `html,body{margin:0;width:100%;height:100%;background:red}
                #parent{position:absolute;inset:0;opacity:${parent}}
                #filter{position:absolute;left:40px;top:20px;width:80px;height:60px;
                opacity:${opacity};backdrop-filter:${filter}}`;
            const html = '<body><div id=parent><div id=filter></div></div></body>';
            fs.writeFileSync(path.join(output, `${name}.css`), css);
            fs.writeFileSync(path.join(output, `${name}.html`), html);
            await page.setContent(`<style>${css}</style>${html}`);
            const png = await page.screenshot({path: path.join(output, `${name}.png`)});
            const pixel = await page.evaluate(async data => {
                const image = new Image();
                image.src = 'data:image/png;base64,' + data;
                await image.decode();
                const canvas = document.createElement('canvas');
                canvas.width = image.width; canvas.height = image.height;
                const context = canvas.getContext('2d');
                context.drawImage(image, 0, 0);
                return Array.from(context.getImageData(80, 50, 1, 1).data);
            }, Buffer.from(png).toString('base64'));
            const passed = Math.abs(pixel[0] - expectedRed) <= 1 && pixel[1] === 0 && pixel[2] === 0 && pixel[3] === 255;
            rows.push({name, opacity, parent, filter, sample: [80, 50], pixel, expectedRed, passed});
        }
        fs.writeFileSync(receipt, JSON.stringify({browser: await browser.version(), rows}, null, 2));
        console.log(rows.map(row => `${row.passed ? 'PASS' : 'FAIL'} ${row.name}: ${row.pixel}`).join('\n'));
        if (rows.some(row => !row.passed)) process.exitCode = 1;
    } finally { await browser.close(); }
})().catch(error => { console.error(error); process.exitCode = 1; });
