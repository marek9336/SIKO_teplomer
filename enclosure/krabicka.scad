// Krabička pro Waveshare ESP32-P4-ETH (PoE) + DHT11 modul
// ----------------------------------------------------------
// Dvě oddělené části:
//   - hlavní krabička (deska ESP, RJ45 a USB-C ven, větrání nahoru),
//   - komora čidla přilepená v rohu u USB-C (společná stěna – šetří materiál; ohřev od ESP
//     dorovnat kalibrací v nastavení), dole u stolu – teplo z ESP stoupá nahoru.
// Kabely DHT11 zůstávají na dupont konektorech, projdou otvorem ve společné stěně.
//
// Tisk (Ender 3, PETG nebo PLA, 0,2 mm vrstva, bez podpěr):
//   base  – dnem dolů
//   lid   – vrchem dolů (už je tak otočené)
//   podcap – plochou stranou dolů
//   fittest – zkušební rámeček: ověří obrys desky a montážní díry (tisk ~10 min)
//
// Export: openscad -D part=1 -o base.stl krabicka.scad
//   part: 0 = vše (náhled), 1 = base, 2 = lid, 3 = podcap, 4 = fittest

part = 0;

// ---------- deska ESP32-P4-ETH (z výkresu Waveshare) ----------
pcb_w = 21.0;        // šířka DPS
pcb_l = 77.9;        // délka DPS (od hrany u RJ45 k hraně u USB-C)
pcb_t = 1.6;
holes = [[1.4, 22.2], [19.6, 22.2], [1.4, 76.3], [19.6, 76.3]];  // montážní díry (x, y) od rohu u RJ45
peg_d = 1.5;         // kolíček do montážní díry

// ---------- odhady (doměř pravítkem a uprav) ----------
rj_w = 16.6;         // šířka RJ45
rj_h = 13.8;         // výška RJ45 nad DPS
rj_over = 3.5;       // o kolik RJ45 přečnívá přes hranu DPS
rj_x = pcb_w / 2;    // střed RJ45 napříč
usb_x = pcb_w / 2;   // střed USB-C napříč
usb_open = [12.5, 7.5];   // otvor pro konektor kabelu USB-C (š × v)
top_h = 24;          // prostor nad DPS: PoE Module (B) sahá 19,5 mm (změřeno) + ~4 mm vzduch na větrání
// PoE Module (B): leží nad DPS cca od 20 do 56 mm od hrany u RJ45, šířkou jako DPS (vejde se do side_room)
bot_h = 25;          // prostor pod DPS: kolíky + dupont konektory (~18 mm) + ohyb kabelů do kanálku (32→25 po zkoušce)
front_thin = 10;     // přední sloupky (u RJ45): tenká část pod DPS – vedle jsou tlačítka BOOT/RESET
btn_y = 17.2;        // boční tlačítka BOOT/RESET (vzdálenost od hrany u RJ45)

// ---------- komora čidla (DHT11 modul 28 × 12 mm + konektory) ----------
pod_in = [15, 48, 15];   // vnitřní rozměr komory (š, d, v)
arm_in = [12, 11];       // průchod kabelů společnou stěnou (š, v; horní hrana do špičky)

// ---------- obecné ----------
wall = 2.0;
floor_t = 2.0;
clr = 0.6;           // vůle kolem DPS
side_room = 2.4;     // místo po stranách DPS (PoE modul může být širší)
fit = 0.25;          // vůle mezi víkem a spodkem
lip_band = 1.6;      // pás, kterým je vodicí lem víka přichycený ke stěně
$fn = 40;

// ---------- odvozené rozměry ----------
in_w = pcb_w + 2 * side_room;
y0 = -rj_over + wall;                 // začátek vnitřku (RJ45 lícuje s vnější stěnou)
in_l = (pcb_l + clr) - y0;
out_w = in_w + 2 * wall;
out_l = in_l + 2 * wall;
z_pcb = floor_t + bot_h;              // spodní strana DPS
z_split = z_pcb + pcb_t;              // dělicí rovina = horní strana DPS
out_h = z_split + top_h + wall;
px = side_room;                       // posun DPS v krabičce (x)

// sloupek pod montážní dírou: tenký krk + kolíček; u předních děr je silná část níž a odsunutá od tlačítek
module post(h_total, front) {
  thin = front ? front_thin : 3;
  translate([0, front ? 1.5 : 0, 0]) cylinder(d = 5, h = h_total - thin + 0.1);
  cylinder(d = 2.6, h = h_total);
  cylinder(d = peg_d, h = h_total + pcb_t * 0.75);
}

// souřadnice: x napříč (0 = vnitřní levá stěna), y podél DPS (0 = hrana DPS u RJ45), z nahoru

module rbox(s, r = 1.5) {   // kvádr se zaoblenými svislými hranami
  hull() for (i = [r, s[0] - r], j = [r, s[1] - r]) translate([i, j, 0]) cylinder(r = r, h = s[2]);
}

module shell_outer() { translate([-wall, y0 - wall, 0]) rbox([out_w, out_l, out_h]); }
module shell_inner() { translate([0, y0, floor_t]) cube([in_w, in_l, out_h]); }

// otvor do stěny s horní hranou do špičky (jako kapka) – tiskne se bez mostu
module drop_shape(w, h) { polygon([[0, 0], [w, 0], [w, max(0, h - w / 2)], [w / 2, h], [0, max(0, h - w / 2)]]); }
module slot_x(d, w, h) { rotate([90, 0, 90]) linear_extrude(d) drop_shape(w, h); }                  // skrz stěnu ve směru x
module slot_y(d, w, h) { translate([0, d, 0]) rotate([90, 0, 0]) linear_extrude(d) drop_shape(w, h); }  // skrz stěnu ve směru y

module slots(n, len, w, pitch) { for (i = [0 : n - 1]) translate([i * pitch, 0, 0]) cube([w, len, 20]); }

// otvory skrz obě části
module cutouts() {
  // RJ45
  translate([px + rj_x - rj_w / 2 - 0.4, y0 - wall - 1, z_split - 0.5]) cube([rj_w + 0.8, wall + 2, rj_h + 1]);
  // USB-C (konektor je částečně pod hranou DPS)
  translate([px + usb_x - usb_open[0] / 2, pcb_l + clr - 1, z_split - 4]) cube([usb_open[0], wall + 3, usb_open[1] + 1]);
  // BOOT / RESET z boku (špendlíkem)
  for (sx = [-wall - 1, in_w - 1]) translate([sx, btn_y - 2, z_pcb - 4]) cube([wall + 2, 4, 4]);
}

module ears(h, d, h_pod = 0, drop = 0, drop_pod = 0, up = 0, head_d = 6.5) {   // úchyty pro šrouby M3 na dlouhých stranách
  // úchyt vpravo u USB-C je nad komorou čidla: h_pod > 0 ho zkrátí shora dolů (víčko komory se zasune bokem)
  // drop > 0: šikmá podpěra pod úchytem ke stěně (45°) – tiskne se bez převisu, díra pro šroub prochází skrz
  // up > 0: totéž nad úchytem (víko se tiskne vzhůru nohama), s dírou pro hlavu šroubu až na úchyt
  for (y = [y0 + 8, pcb_l - 8], sx = [-wall - 6, in_w + wall])
    let(over_pod = h_pod > 0 && sx > 0 && y > pcb_l / 2,
        hh = over_pod ? h_pod : h,
        dd = over_pod ? drop_pod : drop,
        wx = sx < 0 ? 6 : 0)          // místní x stěny
    translate([sx, y - 4, h - hh]) difference() {
      union() {
        cube([6, 8, hh]);
        if (dd > 0) translate([0, 8, 0]) rotate([90, 0, 0]) linear_extrude(8)
          polygon([[wx, 0], [6 - wx, 0], [wx, -dd]]);
        if (up > 0) translate([0, 8, 0]) rotate([90, 0, 0]) linear_extrude(8)
          polygon([[wx, hh], [6 - wx, hh], [wx, hh + up]]);
      }
      translate([3, 4, -dd - 1]) cylinder(d = d, h = hh + dd + 2);
      if (up > 0) translate([3, 4, hh]) cylinder(d = head_d, h = up + 1);
    }
}

// ---------- spodek ----------
module base() {
  difference() {
    union() {
      intersection() { shell_outer(); translate([-50, -50, 0]) cube([200, 200, z_split]); }
      translate([0, 0, z_split - 8]) ears(8, 2.5, 4, 6, 3);   // nad komorou jen mírný klín – víčko komory musí projít pod ním
      arm_and_pod();
    }
    shell_inner();
    cutouts();
    // větrání: nasávání nízko na levé straně (dál od čidla), odvod pod DPS
    translate([-wall - 1, 8, floor_t + 2]) for (i = [0 : 6]) translate([0, i * 8, 0]) slot_x(wall + 2, 4, 5);
    translate([-wall - 1, 8, z_pcb - 7]) for (i = [0 : 6]) translate([0, i * 8, 0]) slot_x(wall + 2, 4, 5);
    // průchod kabelů do komory
    translate([in_w - 1, hole_y - arm_in[0] / 2, floor_t + 2]) slot_x(wall + 2, arm_in[0], arm_in[1]);
  }
  // sloupky s kolíčky do montážních děr
  for (h = holes) translate([px + h[0], h[1], floor_t - 0.1]) post(bot_h + 0.1, h[1] < pcb_l / 2);
  // žebra: tlustá část sloupku spojená s boční stěnou (u předních o 2 mm nižší kvůli pinům)
  for (h = holes) let(front = h[1] < pcb_l / 2, cx = px + h[0], cy = h[1] + (front ? 1.5 : 0),
                      top = bot_h - (front ? front_thin + 2 : 3), wx = cx < in_w / 2 ? 0 : in_w)
    translate([min(cx, wx) - (wx > 0 ? 0 : 0.1), cy - 0.8, floor_t - 0.1]) cube([abs(cx - wx) + 0.1, 1.6, top + 0.1]);
}

// ---------- komora čidla (v rohu u USB-C, společná stěna s krabičkou) ----------
pod_x = in_w;                                          // levá stěna komory = pravá stěna krabičky
pod_y = y0 - wall + out_l - (pod_in[1] + 2 * wall);    // konec komory lícuje s koncem krabičky
hole_y = pod_y + 9;                                    // průchod kabelů u konektorového konce modulu
module arm_and_pod() {
  difference() {
    translate([pod_x, pod_y, 0]) rbox([pod_in[0] + 2 * wall, pod_in[1] + 2 * wall, floor_t + pod_in[2]]);
    // průchod kabelů společnou stěnou
    translate([in_w - 1, hole_y - arm_in[0] / 2, floor_t + 2]) slot_x(wall + 2, arm_in[0], arm_in[1]);
    // dutina komory
    translate([pod_x + wall, pod_y + wall, floor_t]) cube([pod_in[0], pod_in[1], pod_in[2] + 1]);
    // větrání komory: podélné štěrbiny na obou bocích, na konci a mřížka ve dně
    for (sx = [pod_x + wall + pod_in[0] - 1])   // jen vnější bok (levý je společná stěna)
      for (i = [0 : 4]) translate([sx, pod_y + 14 + i * 7, floor_t + 3]) slot_x(wall + 2, 3.5, pod_in[2] - 5);
    translate([pod_x + wall + 2, pod_y + pod_in[1] + wall - 1, floor_t + 3]) for (i = [0 : 2]) translate([i * 4, 0, 0]) slot_y(wall + 2, 2.2, pod_in[2] - 5);
    for (i = [0 : 4]) translate([pod_x + wall + 1.5, pod_y + 16 + i * 6.5, -1]) cube([pod_in[0] - 3, 3, floor_t + 2]);
  }
  // lišty pod modul DHT11 (vzduch proudí i pod ním)
  for (sx = [pod_x + wall, pod_x + wall + pod_in[0] - 1.6]) translate([sx, pod_y + wall + 14, floor_t - 0.1]) cube([1.6, pod_in[1] - 14, 3]);
}

// ---------- víko ----------
module lid_raw() {
  difference() {
    union() {
      intersection() { shell_outer(); translate([-50, -50, z_split]) cube([200, 200, 100]); }
      translate([0, 0, z_split]) ears(4, 3.4, up = 6);
      // vodicí lem uvnitř spodku – nahoře přechází v pás 1,6 mm spojený se stěnou víka (jinak by visel ve vzduchu)
      translate([fit, y0 + fit, z_split - 3]) cube([in_w - 2 * fit, in_l - 2 * fit, 3.01]);
      translate([0, y0, z_split - 0.01]) cube([in_w, in_l, lip_band + 0.01]);
    }
    // vnitřek víka nad pásem + vnitřek lemu a pásu
    translate([0, y0, z_split + lip_band]) cube([in_w, in_l, out_h - wall - z_split - lip_band]);
    translate([fit + 1.2, y0 + fit + 1.2, z_split - 3.1]) cube([in_w - 2 * fit - 2.4, in_l - 2 * fit - 2.4, lip_band + 3.2]);
    cutouts();
    // RJ45 / USB vedou i lemem
    // větrání nahoře – teplo odchází vzhůru, pryč od čidla
    for (i = [0 : 8]) translate([3, y0 + 8 + i * 7, out_h - wall - 1]) cube([in_w - 6, 3, wall + 2]);
  }
  // přítlačné kolíky na DPS u USB konce (u RJ45 je PoE modul)
  for (h = [holes[2], holes[3]]) translate([px + h[0], h[1], z_split + 0.3]) difference() {
    cylinder(d = 3.2, h = out_h - wall - z_split - 0.3 + 0.1);
    translate([0, 0, -0.1]) cylinder(d = peg_d + 0.6, h = 1.6);
  }
}
module lid() { translate([0, 0, out_h]) mirror([0, 0, 1]) lid_raw(); }   // pro tisk vrchem dolů

// ---------- víčko komory čidla ----------
module podcap() {
  difference() {
    union() {
      // deska jen na šířku vnitřku komory – jedna dlouhá stěna je společná s krabičkou a jde výš;
      // souměrné, takže víčko jde nasadit oběma směry (leží na koncových stěnách)
      translate([wall + fit, 0, 0]) rbox([pod_in[0] - 2 * fit, pod_in[1] + 2 * wall, 1.6], 1);
      translate([wall + fit, wall + fit, 1.5]) difference() {
        cube([pod_in[0] - 2 * fit, pod_in[1] - 2 * fit, 2.5]);
        translate([1.2, 1.2, -1]) cube([pod_in[0] - 2 * fit - 2.4, pod_in[1] - 2 * fit - 2.4, 5]);
      }
    }
    for (i = [0 : 6]) translate([wall + 2, wall + 12 + i * 5, -1]) cube([pod_in[0] - 4, 2.5, 5]);
  }
}

// ---------- zkušební rámeček ----------
// Obvodový rám přesně v obrysu desky (+ vůle) a 4 sloupky s kolíčky do montážních děr.
// Deska leží na sloupcích nad kolíky lišty; zkontroluj, že kolíčky trefí díry a deska sedí v rámu.
fit_post_h = 12;
module fittest() {
  difference() {
    translate([-clr - 3, -clr - 3, 0]) cube([pcb_w + 2 * clr + 6, pcb_l + 2 * clr + 6, 1.6]);
    translate([-clr, -clr, -1]) cube([pcb_w + 2 * clr, pcb_l + 2 * clr, 4]);
  }
  for (h = holes) {
    translate([h[0], h[1], 0]) post(fit_post_h, h[1] < pcb_l / 2);
    // můstek ke rámu
    bx = h[0] < pcb_w / 2 ? -clr - 3 : h[0];
    translate([bx, h[1] - 1.5, 0]) cube([h[0] < pcb_w / 2 ? h[0] + clr + 3 : pcb_w - h[0] + clr + 3, 3, 1.6]);
  }
}

if (part == 1) base();
else if (part == 2) lid();
else if (part == 3) podcap();
else if (part == 4) fittest();
else {
  base();
  %translate([0, 0, 0]) lid_raw();
  translate([pod_x, pod_y, floor_t + pod_in[2] + 8]) podcap();
}
