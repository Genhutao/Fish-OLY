// The login illustration uses a fixed star field, so hydration, tab switches
// and form input never change the positions of lights or ripples.
const stars = Array.from({ length: 132 }, (_, i) => ({
  x: ((i * 433 + i * i * 29) % 809) - 35,
  y: ((i * 859 + i * i * 13) % 568) + 12,
  size: i % 9 === 0 ? 1.7 : i % 3 === 0 ? 1.2 : .75,
}))

export function ConstellationLogo() {
  return (
    <svg viewBox="0 0 44 44" width="38" height="38" fill="none" aria-hidden>
      <circle cx="22" cy="22" r="19" stroke="currentColor" strokeWidth="1.5" />
      <path d="M6 28Q13 8 30 17Q35 19 34 24Q29 31 19 27L11 21Q14 34 24 36Q12 37 6 28Z" fill="currentColor" />
      <path d="M27 4V14M22 9H32" stroke="currentColor" strokeLinecap="round" strokeWidth="1.6" />
      <circle cx="29" cy="22" r="1.5" fill="#19283e" />
    </svg>
  )
}

export function NightSky() {
  return (
    <svg className="night-sky" viewBox="0 0 740 900" preserveAspectRatio="xMidYMid slice" aria-hidden>
      <defs>
        <linearGradient id="dusk" x2="0" y2="1">
          <stop stopColor="#111a37" /><stop offset=".37" stopColor="#22365a" />
          <stop offset=".68" stopColor="#6496a1" /><stop offset=".8" stopColor="#ddad87" />
        </linearGradient>
        <radialGradient id="shine"><stop stopColor="#ffe8ae" stopOpacity=".55"/>
          <stop offset=".48" stopColor="#ffdc98" stopOpacity=".2"/><stop offset="1" stopColor="#feebaf" stopOpacity="0"/>
        </radialGradient>
        <linearGradient id="pearl" x2=".4" y2="1">
          <stop stopColor="#fffdef"/><stop offset=".68" stopColor="#ffeca8"/><stop offset="1" stopColor="#f5bf7b"/>
        </linearGradient>
        <linearGradient id="tide" x2=".12" y2="1">
          <stop stopColor="#82b2ae"/><stop offset=".35" stopColor="#437489"/><stop offset="1" stopColor="#172b48"/>
        </linearGradient>
        <linearGradient id="silk" x2=".82" y2=".35">
          <stop stopColor="#eb8e63"/><stop offset=".5" stopColor="#d45445"/><stop offset="1" stopColor="#8e373f"/>
        </linearGradient>
        <linearGradient id="ivory" x2=".15" y2="1">
          <stop stopColor="#fff3c7"/><stop offset=".5" stopColor="#fffcda"/><stop offset="1" stopColor="#edbb88"/>
        </linearGradient>
        <pattern id="scales" width="15" height="14" patternUnits="userSpaceOnUse">
          <path d="M0 0 Q7.5 13 15 0 M-7.5 7 Q0 20 7.5 7 Q15 20 22.5 7" fill="none" stroke="#955625" strokeWidth=".8" opacity=".36"/>
        </pattern>
        <path id="spark" d="M0 -10Q1 -1 7 0Q1 1 0 10Q-1 1 -7 0Q-1 -1 0 -10Z" />
        <path id="fir" d="M0 0L-5 18L-3 16L-10 31L-5 28L-15 46L-7 42L-19 63L-4 58L-2 72H2L4 58L20 64L7 42L15 47L5 27L10 31L4 16L6 19Z" />
        <path id="body-fish" d="M163 396C155 380 192 345 254 346C319 347 367 388 420 400Q469 412 514 380L524 396Q492 473 383 461C284 454 255 402 189 403Q166 403 163 396Z" />
      </defs>
      <path fill="url(#dusk)" d="M0 0H740V900H0Z"/>
      <circle cx="370" cy="375" r="345" fill="url(#shine)"/>
      <g fill="#fff5d2">
        {stars.map((s, i) => <circle key={i} cx={s.x} cy={s.y} r={s.size} opacity={.38 + (i % 6) * .1} />)}
        {[[135,244],[256,156],[526,216],[613,443],[127,424],[332,543],[562,126],[61,302],[414,70]].map(([x,y],i) =>
          <use key={x} href="#spark" x={x} y={y} className="shimmer" style={{ animationDelay: -i * 1.37 + 's' }} />)}
      </g>
      <g stroke="#f7dda5" strokeWidth="1" fill="none">
        <circle cx="370" cy="375" r="205" opacity=".3" />
        <circle cx="370" cy="375" r="180" opacity=".6" strokeDasharray="1 6"/>
        <ellipse cx="370" cy="375" rx="295" ry="122" transform="rotate(-23 370 375)" opacity=".52" />
        <path d="M-20 273C99 508 541 641 764 290" opacity=".28" />
      </g>
      <circle cx="370" cy="375" r="157" fill="url(#pearl)" />
      <g fill="#fff6d8" opacity=".76">
        <path d="M-36 320Q41 309 70 318Q122 311 206 329L122 330Z"/>
        <path d="M467 277Q557 260 607 269Q646 255 759 263L739 273Z"/>
        <path d="M64 486Q142 469 177 480Q213 471 310 484L188 487Z"/>
      </g>
      <g className="sky-koi">
        <g transform="rotate(13 352 394)">
          <path d="M329 375C340 323 379 297 419 302Q383 321 387 358L406 400Z" fill="url(#silk)" />
          <path d="M340 375Q355 320 404 307M352 378Q365 331 400 314M365 378Q375 344 388 331" fill="none" stroke="#ffbc76" strokeWidth="2"/>
          <path d="M502 389C539 326 497 289 606 244C553 296 602 329 558 371C596 374 657 356 675 300Q660 410 556 423L502 399Z" fill="url(#silk)"/>
          <g fill="none" stroke="#ffc486" strokeWidth="1.6" opacity=".8">
            <path d="M513 390Q555 361 548 317Q548 285 594 252M526 390Q567 354 564 311Q563 280 587 266"/>
            <path d="M518 391Q611 428 667 322M513 390Q629 409 671 310M513 390Q625 440 661 351"/>
          </g>
          <use href="#body-fish" fill="url(#ivory)"/>
          <path d="M259 346Q321 346 381 386Q364 411 376 437Q356 426 348 430Q298 442 307 406Q314 385 290 379Q266 386 259 346Z" fill="url(#silk)"/>
          <path d="M174 372Q201 346 250 346C225 355 257 384 217 384Q186 374 174 372Z" fill="#e35a3a"/>
          <path d="M404 396Q456 418 508 383L521 395Q498 440 451 453Q435 447 446 432Q451 419 422 421Z" fill="#c34739" />
          <use href="#body-fish" fill="url(#scales)"/>
          <path d="M247 373Q251 414 213 405" stroke="#945c37" fill="none" opacity=".64"/>
          <path d="M255 390Q236 437 309 480Q313 429 255 390Z" fill="url(#silk)"/>
          <path d="M255 393Q244 435 305 474M255 393Q270 440 309 476M255 393Q291 432 309 476" stroke="#ffce91" fill="none" strokeWidth="1.5" />
          <circle cx="193" cy="383" r="9" fill="#f3bb69"/><circle cx="192" cy="383" r="6" fill="#28213b"/><circle cx="190" cy="381" r="2.2" fill="#fffce4"/>
          <path d="M174 399Q143 398 132 417M176 400Q142 416 151 444" stroke="#ffe5a8" strokeWidth="2" fill="none" strokeLinecap="round"/>
        </g>
      </g>
      <path d="M0 553L39 545L82 575L149 558L238 609L301 587L331 600L371 589L446 610L536 550L585 572L653 522L698 539L755 519V688H0Z" fill="#4e7184"/>
      <path d="M-5 558Q158 576 250 657L352 630L385 636L485 601L551 602L655 545L740 550V708H0Z" fill="#34536b" />
      <path d="M0 684H740V900H0Z" fill="url(#tide)"/>
      <g strokeLinecap="round">
        {Array.from({length:68},(_,i) => {
          const x = 340 + (i * 37 % 80 - 40) * (1 + i / 52)
          const y = 687 + i * 3
          return <path key={i} stroke="#ffe299" opacity={.84-i*.01} strokeWidth={i%3+1} d={'M'+x+' '+y+'h'+(i*23%80+9)} />
        })}
        {Array.from({length:90},(_,i) => <path key={i} d={'M'+ (i*71%750)+' '+(695+i*29%204)+'h'+(9+i*19%75)} stroke="#bce4e4" opacity=".24" />)}
      </g>
      <g fill="#1a304a">
        <path d="M0 547Q142 579 211 665L300 689H0ZM463 683Q555 671 611 610L745 565V692Z"/>
        {Array.from({length:30},(_,i) => {
          const x = i*8, y=530+x*.55 - 35*Math.sin(i*3.7)
          return <g key={i}><use href="#fir" transform={'translate('+x+' '+y+') scale('+(1.8-i*.047)+')'}/><use href="#fir" transform={'translate('+(737-x)+' '+(y+4)+') scale('+(2-i*.05)+')'}/></g>
        })}
      </g>
      <path d="M0 674Q70 719 291 728Q185 755 84 742L0 769ZM740 644Q674 701 532 711Q586 728 725 724L740 735Z" fill="#14263f"/>
      <g fill="#ffe49c">
        {[[71,668],[112,671],[175,678],[215,687],[565,681],[574,681],[614,672],[690,665]].map(([x,y]) => <g key={x}>
          <circle cx={x} cy={y} r="2.8"/><circle cx={x} cy={y} r="20" fill="url(#shine)"/>
        </g>)}
      </g>
    </svg>
  )
}
