import { useId } from 'react'
import { cn } from './ui'

type AvatarProps = { id?: string; icon?: string; size?: number; className?: string }

/** Original portrait miniatures for the two default avatar choices. Edited
 * avatars always take precedence. User-supplied strings are rendered as text. */
export function Avatar({ id, icon, size = 42, className }: AvatarProps) {
  const moon = id === 'seed-1' && icon === '🌙'
  const sun = id === 'seed-2' && icon === '☀️'
  return (
    <span aria-hidden className={cn('inline-grid shrink-0 select-none place-items-center overflow-hidden rounded-full border border-border bg-field leading-none', className)}
      style={{ width: size, height: size, fontSize: size * .47 }}>
      {moon || sun ? <Portrait moon={moon} /> : <span className="max-w-full truncate">{icon || '✦'}</span>}
    </span>
  )
}

function Portrait({ moon }: { moon: boolean }) {
  const hair = moon ? '#dfe8f5' : '#ffcf76'
  const mid = moon ? '#a5b8d5' : '#f09848'
  const shadow = moon ? '#62799b' : '#bd5734'
  const iris = moon ? '#b64855' : '#307d84'
  return (
    <svg viewBox="0 0 100 100" width="100%" height="100%">
      <rect width="100" height="100" fill={moon ? '#364c73' : '#558482'} />
      <circle cx="51" cy="45" r="40" fill={moon ? '#7a9bbe' : '#a7d4bb'} />
      <path fill={shadow} d="M17 42Q13 16 47 12Q78 5 86 43L95 94H5Q17 61 17 42Z"/>
      {moon && <>
        <path d="M79 31Q103 19 97 49L84 39Q104 48 95 82L84 71Z" fill="#a73552"/>
        <path d="M17 42Q17 67 5 82L8 100H34L38 40ZM77 46Q98 78 91 99H63L60 43Z" fill={mid}/>
      </>}
      <path d="M13 100Q15 84 37 81L42 69H58L62 81Q87 85 90 100Z" fill="#efad99"/>
      <path d="M10 100Q15 84 34 80L50 92L65 80Q84 82 91 100Z" fill={moon ? '#33436c' : '#24494d'}/>
      <path d="M30 80L36 77L50 90L63 77L70 81L50 100Z" fill="#fdf1d8"/>
      <path d="M26 43Q24 69 49 80Q78 72 76 41L65 26H36Z" fill="#ffddc3"/>
      <path d="M26 42L36 30L61 23L78 39L70 48L63 41L45 47L46 42L30 52Z" fill="#efb09d" opacity=".64"/>
      <path d="M31 58Q34 56 39 58M60 58Q66 56 69 58" fill="none" stroke="#ed9c87" strokeWidth="2.5" strokeLinecap="round" opacity=".5"/>
      {[38,62].map(x => <g key={x} transform={'translate(' + x + ' 52)'}>
        <ellipse rx="4.7" ry="5.9" fill={iris}/>
        <path d="M-4 0Q-2 -8 3 -4L4 0Z" fill="#452d3d"/>
        <circle cx="1.7" cy="-2.9" r="1.5" fill="white"/>
        <path d="M-7 -3Q-1 -7 6 -4" stroke="#462e3b" strokeWidth="2.3" fill="none" strokeLinecap="round"/>
      </g>)}
      <path d={moon ? 'M46 67Q50 65 53 67' : 'M45 65Q50 71 56 64'} fill="none" stroke="#ba6662" strokeWidth="1.5" strokeLinecap="round"/>
      {moon ? <>
        <path fill={hair} d="M17 55Q10 18 39 9Q80 -2 86 39Q88 58 81 82L76 67L75 79L69 38L57 44L60 32Q54 39 42 42L46 34L33 43L31 38L25 66L23 78L18 63Z"/>
        <path fill={mid} d="M19 56L19 38Q27 19 42 16Q25 28 19 56ZM39 40Q59 24 59 14Q61 30 39 40ZM62 17Q76 28 75 54Z"/>
        <path d="M24 32L31 24M38 20L46 17M53 16L58 15" stroke="#fff" strokeWidth="3" strokeLinecap="round" opacity=".7"/>
        <path d="M79 21L82 29L89 31L83 35L81 42L77 35L70 33L76 29Z" fill="#fadd99"/>
        <circle cx="80" cy="32" r="3" fill="#a63549"/>
        <path d="M80 38V60" stroke="#ffd99b" strokeWidth="1.5"/>
        <path d="M80 54L83 60L80 66L77 60Z" fill="#b74252"/>
      </> : <>
        <path fill={hair} d="M16 48L8 54L14 37L8 39Q12 22 28 18L16 16L36 11L31 5L48 9L61 0L59 9Q76 5 88 22L80 21Q93 28 92 48L85 43L90 62L82 56L80 71L75 49L64 34L65 43L54 32Q57 43 39 45L41 38L30 45L25 58L23 66L18 57L9 62Z"/>
        <path fill={mid} d="M12 49L28 29L20 50L14 56ZM33 43L52 22L44 38ZM76 17L87 43L73 28Z"/>
        <path d="M24 24L36 18M43 17L51 15" stroke="#ffe9ad" strokeWidth="4" strokeLinecap="round"/>
        <path d="M50 85L55 92L50 99L45 92Z" fill="#ffcb64" stroke="#9c5232"/>
        <path d="M82 17L85 24L93 26L85 29L83 36L80 29L72 26L80 24Z" fill="#fff7c6"/>
      </>}
    </svg>
  )
}

const palettes: Record<string, string[]> = {
  'moon-court': ['#13203c','#526d8e','#86b0b4','#fde6ac','#385a79','#233d55','#16263b'],
  'academy': ['#414569','#cc836f','#ffdf97','#fff1ba','#966877','#674965','#3d3554'],
  'bookstore': ['#2f2c44','#974f44','#f4ba79','#ffcf80','#844942','#542e3b','#302337'],
  'rain-street': ['#172437','#45647c','#97b9bd','#baf2df','#3a566c','#25394b','#142331'],
}

function Pine({ x, y, size }: { x: number; y: number; size: number }) {
  return <path transform={'translate(' + x + ',' + y + ') scale(' + size + ')'}
    d="M0 0L-5 10L-3 9L-9 18L-5 17L-13 27L-1 24V30H1V24L13 27L5 17L9 18L3 9L5 10Z" />
}

function Buildings({ scene, ink, accent }: { scene: string; ink: string; accent: string }) {
  if (scene === 'academy') return (
    <g fill={ink}>
      <path d="M118 118V79H135V57L145 35L155 57V79H168V71L183 43L196 71V79H211V51L220 21L229 51V94L239 99V118Z" />
      <path d="M220 24V13L231 17L220 20ZM145 38V27L154 29L145 32Z"/>
      <path d="M235 90H294V96H282V113H275V106A9 9 0 0 0 257 106V113H249V106A9 9 0 0 0 231 106Z"/>
      <g fill={accent}>{[142,148,217,223].map(x => <rect key={x} x={x} y={x < 160 ? 63 : 56} width="2" height="7" rx="1"/>)}
        <circle cx="182" cy="72" r="4"/>{[133,144,155,166,177,188,199,210,221].map(x => <rect key={x} x={x} y="91" width="3" height="7" rx="1.5"/>)}
      </g>
    </g>
  )
  if (scene === 'rain-street') return (
    <g fill={ink}>
      {[0, 1, 2, 3, 4, 5, 6, 7].map(i => <g key={i} transform={'translate(' + i * 40 + ' ' + [55,22,48,62,79,39,51,14][i] + ')'}>
        <path d="M0 0H40V119H0ZM6 0V-4H22V0ZM25 0V-9H26V0Z" />
        <path fill={accent} opacity={i % 2 ? .5 : .8} d="M8 6H11V12H8ZM15 6H18V12H15ZM29 17H32V23H29ZM8 30H11V36H8Z"/>
      </g>)}
      <path d="M2 48Q150 117 309 43M37 45Q160 126 306 63" fill="none" stroke={ink} strokeWidth="1.5"/>
      {[108,230].map(x => <g key={x} transform={'translate(' + x + ' 68)'}>
        <path d="M0 72V0H16V3H3V72Z"/><rect x="10" y="3" width="9" height="4" rx="2" fill="#f8c587"/>
      </g>)}
    </g>
  )
  if (scene === 'bookstore') return (
    <g fill={ink}>
      <path d="M45 121V45H138V34H240V42H306V121Z"/>
      <path fill={accent} d="M59 57H119V103H59ZM163 62A14 14 0 0 1 191 62V107H163ZM207 62A14 14 0 0 1 235 62V107H207ZM251 62A14 14 0 0 1 279 62V107H251Z"/>
      <path d="M58 70H121M58 85H121M157 70H290M157 90H290M176 40V110M221 40V110M266 40V110" stroke={ink} strokeWidth="3"/>
      {[0,1,2].map(i => <path key={i} transform={'translate(0 ' + (i * 15) + ')'} d="M64 69V59H66V69H68V58H71V69H73V61L76 60L79 69H84V59H89V69H91V57H96V69H102L105 58L109 59L106 69H113V62H116V70H64Z"/>)}
    </g>
  )
  return (
    <g fill={ink}>
      <path d="M183 119V111H191V70H196V111H226V70H231V111H238V119ZM174 69Q202 61 211 47Q219 60 247 69L255 65Q252 73 241 74H181Q172 73 167 65ZM211 50V37H213V51Z"/>
      <path stroke={ink} strokeWidth="2.5" d="M194 82H228M194 101H228M193 90H198V101H204V90H210V101H217V90H223V101H228"/>
      <g fill={accent}><rect x="180" y="75" width="5" height="9" rx="2.5"/><rect x="237" y="75" width="5" height="9" rx="2.5"/></g>
      <path d="M87 116Q130 63 185 114V117Q130 77 93 121Z"/>
    </g>
  )
}

/** Shared vector landscapes. IDs are per instance to keep gradient references
 * isolated when several cards and a chat sheet are mounted together. */
export function SceneArt({ scene = 'moon-court', className }: { scene?: string; className?: string }) {
  const id = useId().replace(/:/g, '')
  const [sky, haze, edge, light, far, middle, near] = palettes[scene] || palettes['moon-court']
  const rain = scene === 'rain-street'
  const city = rain || scene === 'bookstore'
  return (
    <svg viewBox="0 0 320 156" preserveAspectRatio="xMidYMid slice" className={className} aria-hidden>
      <defs>
        <linearGradient id={id} x2="0%" y2="100%">
          <stop stopColor={sky}/><stop offset=".48" stopColor={haze}/><stop offset=".76" stopColor={edge}/>
          <stop offset=".77" stopColor={middle}/><stop offset="1" stopColor={near}/>
        </linearGradient>
        <radialGradient id={id + 'l'}><stop stopColor={light} stopOpacity=".66"/><stop offset="1" stopColor={light} stopOpacity="0"/></radialGradient>
      </defs>
      <rect width="320" height="156" fill={'url(#' + id + ')'}/>
      <circle cx="97" cy="52" r="68" fill={'url(#' + id + 'l)'}/>
      <circle cx="97" cy="52" r="22" fill={light}/>
      {!city && Array.from({ length: 19 }, (_, i) => (
        <circle key={i} cx={(i * 71 + 33) % 320} cy={(i * 43 + 5) % 75} r={i % 3 === 0 ? .8 : .45} fill={light} />
      ))}
      <g opacity=".36" fill={light}><path d="M0 63H141L98 65H47L82 67H0ZM106 38H196L158 40H128ZM201 48H320V52H295L313 55H228L259 52Z"/></g>
      <path fill={far} d="M0 38L21 49L34 64L47 68L67 84L89 90L112 77L127 85L148 69L166 81L184 76L221 94L266 76L293 51L320 54V119H0Z" />
      <path fill={middle} d="M0 67L33 83L65 88L113 112L138 106L148 108L174 96L182 100L221 86L257 97L298 77L320 76V119H0Z"/>
      <Buildings scene={scene} ink={near} accent={light}/>
      {!city && <g fill={near}>
        {[0,1,2,3,4,5,6].map(i => <Pine key={i} x={i * 11} y={50 + i * 8} size={2 - i * .18}/>)}
        {[0,1,2,3,4,5].map(i => <Pine key={i} x={320 - i * 10} y={32 + i * 12} size={2.9 - i * .35}/>)}
        <path d="M0 92Q39 97 90 115L123 120L0 126ZM320 84L255 106L218 111L164 119H320Z"/>
      </g>}
      <g fill={light}>{Array.from({ length: 14 }, (_, i) => (
        <rect key={i} y={120 + i * 2.5} x={97 - i * .7 + (i % 3 - 1) * 6} width={12 + i % 5 * 4} height=".8" opacity={.7 - i * .035}/>
      ))}</g>
      <path fill={near} d="M0 124L59 132L32 135L121 151L155 156H0ZM320 127L172 141L219 145L182 156H320Z"/>
      {rain && <g stroke={light} strokeWidth=".6" opacity=".38">{Array.from({ length: 60 }, (_, i) => (
        <path key={i} transform={'translate(' + i * 53 % 320 + ' ' + i * 93 % 156 + ')'} d="M0 0l-4 12" />
      ))}</g>}
    </svg>
  )
}
