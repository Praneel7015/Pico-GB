const fs=require('fs'),{PNG}=require('pngjs');
const names=process.argv.slice(3), out=process.argv[2];
const ims=names.map(n=>PNG.sync.read(fs.readFileSync(n)));
const w=ims[0].width,h=ims[0].height,g=12,W=w*ims.length+g*(ims.length-1);
const o=new PNG({width:W,height:h}); o.data.fill(255);
ims.forEach((im,k)=>{for(let y=0;y<h;y++)for(let x=0;x<w;x++){const s=(y*w+x)*4,d=(y*W+x+k*(w+g))*4;im.data.copy(o.data,d,s,s+4);}});
fs.writeFileSync(out,PNG.sync.write(o));
const f=ims[0],px=(x,y)=>{const i=((y*3+1)*w+x*3+1)*4;return [...f.data.slice(i,i+3)].map(v=>v.toString(16).padStart(2,'0')).join('')};
console.log('fit row 64: x0',px(0,64),'x7',px(7,64),'x8',px(8,64),'x150',px(150,64),'x151',px(151,64),'x159',px(159,64));
