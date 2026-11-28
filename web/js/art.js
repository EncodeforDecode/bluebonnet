// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 The Bluebonnet authors
// The drawings of the guided setup: the radio in its states, the cable, what flashing touches. Inline SVG,
// coloured by the page's own colours (css/style.css, the .art rules), so they follow light and dark mode.

const svg = (viewBox, label, body, cls = "") =>
  `<svg class="art ${cls}" viewBox="${viewBox}" role="img" aria-label="${label}" xmlns="http://www.w3.org/2000/svg">${body}</svg>`;

// What the screen shows in each state
const SCREENS = {
  off: `<rect class="scr off" x="28" y="62" width="64" height="58" rx="4"/>`,
  blank: `<rect class="scr off" x="28" y="62" width="64" height="58" rx="4"/>
          <text class="tiny dim" x="60" y="94" text-anchor="middle">blank</text>`,
  stock: `<rect class="scr stock" x="28" y="62" width="64" height="58" rx="4"/>
          <text class="tiny onscr" x="60" y="84" text-anchor="middle">RT-880G</text>
          <rect class="onscr-fill" x="36" y="92" width="48" height="4" rx="2"/><rect class="onscr-fill" x="36" y="101" width="30" height="4" rx="2"/>`,
  bluebonnet: `<rect class="scr bb" x="28" y="62" width="64" height="58" rx="4"/>
          <g transform="translate(47 66) scale(.42)"><path d="M32 62 V34" stroke="#7fd08a" stroke-width="4" stroke-linecap="round"/>
          <g fill="#fff"><ellipse cx="24" cy="34" rx="7" ry="5"/><ellipse cx="40" cy="34" rx="7" ry="5"/><ellipse cx="25" cy="25" rx="6.5" ry="4.5"/>
          <ellipse cx="39" cy="25" rx="6.5" ry="4.5"/><ellipse cx="26.5" cy="16.5" rx="5.5" ry="4"/><ellipse cx="37.5" cy="16.5" rx="5.5" ry="4"/>
          <ellipse cx="32" cy="8.5" rx="5" ry="5.5"/></g></g>
          <text class="tiny onscr" x="60" y="114" text-anchor="middle">BLUEBONNET</text>`,
  disclaimer: `<rect class="scr bb" x="28" y="62" width="64" height="58" rx="4"/>
          <text class="tiny onscr" x="60" y="74" text-anchor="middle">NOTICE 4/4</text>
          <rect class="onscr-fill" x="34" y="80" width="52" height="3" rx="1.5"/><rect class="onscr-fill" x="34" y="87" width="46" height="3" rx="1.5"/>
          <rect class="onscr-fill" x="34" y="94" width="50" height="3" rx="1.5"/>
          <rect class="go" x="32" y="104" width="56" height="11" rx="3"/><text class="tiny onscr" x="60" y="112.5" text-anchor="middle">HOLD TO ACCEPT</text>`,
  question: `<rect class="scr off" x="28" y="62" width="64" height="58" rx="4"/>
          <text class="big dim" x="60" y="100" text-anchor="middle">?</text>`,
};

// The radio from the front. screen: a key of SCREENS. mark: "ptt" | "on" | "off" | "green" | "" (what to point out).
export function radioArt(screen = "off", mark = "", label = "The radio") {
  const keys = [];
  for (let r = 0; r < 4; r++) for (let c = 0; c < 3; c++) keys.push(`<rect class="key" x="${32 + c * 20}" y="${152 + r * 14}" width="16" height="9" rx="3"/>`);
  const power = mark === "on" || mark === "off";
  return svg("-38 0 176 220", label, `
    <rect class="part" x="26" y="2" width="12" height="50" rx="6"/>
    <rect class="part" x="48" y="30" width="18" height="22" rx="4"/>
    <rect class="part" x="72" y="36" width="16" height="16" rx="4"/>
    <rect class="body" x="18" y="50" width="84" height="164" rx="13"/>
    <rect class="part ${mark === "ptt" ? "mark" : ""}" x="10" y="82" width="10" height="42" rx="4"/>
    ${SCREENS[screen] || SCREENS.off}
    <rect class="key green ${mark === "green" ? "mark" : ""}" x="30" y="130" width="20" height="14" rx="4"/>
    <rect class="key" x="54" y="128" width="12" height="18" rx="4"/>
    <rect class="key red" x="70" y="130" width="20" height="14" rx="4"/>
    ${keys.join("")}
    ${mark === "ptt" ? `<path class="pointer" d="M-30 103 H2 M-7 94 l10 9 l-10 9"/>` : ""}
    ${power ? `<g transform="translate(116 28)"><circle class="badge ${mark}" r="17"/><path class="badge-ink" d="M0 -9 V0 M-6 -5 a9 9 0 1 0 12 0"/></g>
               <text class="lbl strong" x="116" y="64" text-anchor="middle">${mark}</text>` : ""}
    ${mark === "green" ? `<path class="pointer" d="M-30 137 H22 M13 128 l10 9 l-10 9"/>` : ""}
  `, "radio");
}

// The programming cable next to a plain USB-C cable
export function cableArt() {
  return svg("0 0 360 150", "The programming cable has a serial adapter in its USB plug; a plain USB-C cable does not work", `
    <g>
      <rect class="part" x="8" y="22" width="26" height="22" rx="2"/>
      <rect class="body" x="34" y="14" width="74" height="38" rx="7"/>
      <rect class="chip" x="52" y="24" width="34" height="18" rx="2"/>
      <text class="tiny onchip" x="69" y="36" text-anchor="middle">serial</text>
      <path class="wire" d="M108 33 C170 33 170 33 230 33"/>
      <rect class="body" x="230" y="23" width="34" height="20" rx="6"/>
      <rect class="part" x="264" y="27" width="16" height="12" rx="5"/>
      <text class="cap strong" x="8" y="72">Programming cable</text>
      <text class="cap dim" x="8" y="86">A USB serial adapter is built into the plug.</text>
      <circle class="good" cx="330" cy="33" r="13"/><path class="tick" d="M323 33 l5 5 l9 -10"/>
    </g>
    <g transform="translate(0 84)">
      <rect class="part" x="8" y="27" width="16" height="12" rx="5"/>
      <rect class="body" x="24" y="23" width="34" height="20" rx="6"/>
      <path class="wire" d="M58 33 H230"/>
      <rect class="body" x="230" y="23" width="34" height="20" rx="6"/>
      <rect class="part" x="264" y="27" width="16" height="12" rx="5"/>
      <text class="cap strong" x="8" y="62">Plain USB-C cable</text>
      <circle class="nogood" cx="330" cy="33" r="13"/><path class="cross" d="M324 27 l12 12 M336 27 l-12 12"/>
    </g>`, "cable");
}

// What flashing rewrites and what it leaves alone
export function memoryArt() {
  return svg("0 0 470 136", "Flashing rewrites the firmware in the microcontroller; the separate memory chip with the calibration and channels is not touched", `
    <text class="cap strong" x="8" y="14">Microcontroller</text>
    <rect class="body" x="8" y="22" width="150" height="62" rx="6"/>
    <rect class="seg safe" x="16" y="30" width="34" height="46" rx="3"/><text class="tiny dim" x="33" y="56" text-anchor="middle">boot</text>
    <rect class="seg hot" x="54" y="30" width="96" height="46" rx="3"/><text class="tiny onhot" x="102" y="52" text-anchor="middle">firmware</text>
    <text class="tiny onhot" x="102" y="64" text-anchor="middle">rewritten</text>
    <text class="cap dim" x="8" y="100">The boot loader is never touched:</text><text class="cap dim" x="8" y="114">it can always flash again.</text>
    <text class="cap strong" x="240" y="14">Memory chip (4 MB)</text>
    <rect class="body" x="240" y="22" width="216" height="62" rx="6"/>
    <rect class="seg safe" x="248" y="30" width="46" height="46" rx="3"/><text class="tiny dim" x="271" y="52" text-anchor="middle">factory</text><text class="tiny dim" x="271" y="64" text-anchor="middle">calibr.</text>
    <rect class="seg safe" x="298" y="30" width="96" height="46" rx="3"/><text class="tiny dim" x="346" y="52" text-anchor="middle">stock channels</text><text class="tiny dim" x="346" y="64" text-anchor="middle">and settings</text>
    <rect class="seg own" x="398" y="30" width="50" height="46" rx="3"/><text class="tiny dim" x="423" y="52" text-anchor="middle">Bluebonnet</text><text class="tiny dim" x="423" y="64" text-anchor="middle">codeplug</text>
    <text class="cap dim" x="240" y="100">Not touched by flashing. A backup is a</text><text class="cap dim" x="240" y="114">copy of this whole chip; a codeplug</text><text class="cap dim" x="240" y="128">write uses only the last part.</text>`, "memory");
}

// A plug: connected or not
export function plugArt(connected) {
  return svg("0 0 120 60", connected ? "Cable connected" : "Cable not connected", `
    <rect class="body" x="4" y="18" width="40" height="24" rx="6"/><rect class="part" x="44" y="23" width="14" height="14" rx="5"/>
    <g transform="translate(${connected ? 0 : 14} 0)"><rect class="body" x="62" y="12" width="52" height="36" rx="8"/>
    <circle class="${connected ? "good" : "idle"}" cx="98" cy="30" r="5"/></g>`, "plug");
}
