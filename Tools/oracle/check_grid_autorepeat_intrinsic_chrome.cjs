const fs=require('node:fs');
const path=require('node:path');
const {spawnSync}=require('node:child_process');
const {launch}=require('./chrome_test_browser.cjs');
(async()=>{
    // weva_dump (argv[3] or WEVA_DUMP) is compared with Chrome where one is
    // given; without it this records what Chrome does.
    const [receipt,dump=process.env.WEVA_DUMP]=process.argv.slice(2);
    if(!receipt) throw new Error('Expected a receipt path');
    const output=receipt.replace(/\.json$/,'')+'-cases';fs.mkdirSync(output,{recursive:true});
    const browser=await launch({headless:true});const rows=[];
    try{
        const page=await browser.newPage();
        for(const width of [600,960,1920]) for(const repeat of ['auto-fill','auto-fit']) for(const parent of ['grid','flex']) for(const span of [1,2]){
            const name=`${width}-${repeat}-${parent}-${span}`;
            const html='<body><div id=outer><div id=list><div id=cards>'+Array.from({length:11},(_,i)=>`<div class=card${i===0?` style="grid-column:span ${span}"`:''}>Card</div>`).join('')+'</div></div><div id=details>Details</div></div></body>';
            const css=`html,body{margin:0}#outer{display:${parent};grid-template-columns:1fr 380px;gap:24px}#list{flex:1}#details{flex:0 0 380px;height:200px}#cards{display:grid;grid-template-columns:repeat(${repeat},minmax(140px,1fr));gap:16px}.card{height:80px}`;
            const stem=path.join(output,name);fs.writeFileSync(stem+'.html',html);fs.writeFileSync(stem+'.css',css);
            await page.setViewport({width,height:600,deviceScaleFactor:1});await page.setContent(`<style>${css}</style>${html}`);
            const reference=await page.evaluate(()=>['outer','list','cards','details'].map(id=>{const r=document.getElementById(id).getBoundingClientRect();return{id,x:r.x,y:r.y,w:r.width,h:r.height};}));
            if(!dump){rows.push({name,reference,passed:true,maxError:0});continue;}
            const result=spawnSync(dump,[stem+'.html',String(width),'600',stem+'.json',stem+'.css'],{encoding:'utf8'});
            if(result.status!==0) throw new Error(result.stderr||result.stdout);
            const actual=JSON.parse(fs.readFileSync(stem+'.json','utf8')).elements.filter(e=>e.id);
            const maxError=Math.max(...reference.flatMap(r=>['x','y','w','h'].map(k=>Math.abs(r[k]-actual.find(a=>a.id===r.id)[k]))));
            rows.push({name,reference,actual,maxError,passed:maxError<=1});
        }
        fs.writeFileSync(receipt,JSON.stringify({browser:await browser.version(),rows},null,2));
        console.log(`${dump?'':'Chrome only: '}${rows.filter(r=>r.passed).length}/${rows.length} passed; maximum error ${Math.max(...rows.map(r=>r.maxError))}px`);
        if(rows.some(r=>!r.passed))process.exitCode=1;
    }finally{await browser.close();}
})().catch(e=>{console.error(e);process.exitCode=1;});
