// Options > Recomp Settings: the recomp's settings as a page of the game's own Options screen.
// Compiled by tools/option_menu_as.py (tools/as2c.py) and run once in sprite 88 (the rows),
// after the frame script that defines the game's row functions. option_menu.cpp sets rcsData
// first: items separated by "|", fields by "~": page, label, kind (t toggle, c choice,
// a action), default choice, then the choices (an action's one "choice" is its value text).
//
// Calls to the host go through PlayMenuSoundCue (ExternalInterface -> UnrealScript), with
// numbers no real sound cue uses (option_menu.h): change, action, query. A query is answered
// by the next ASHUS_GetGameBGMVolume call, whose result the host replaces.
// The game's rows: 0 Vibration ... 6 Subtitles, 7 the Recomp Settings row added here.
// On the page, row 0 picks the page and rows 1-7 show its settings.
//
// Text is drawn by the game's Scaleform with the disc's own font ($AshUIFont01 from
// UI_Fontlib/gfxfontlib.swf, embedded outlines), never a system font: the page looks the same on
// every platform. Keep labels and values to plain ASCII, which that font library covers.

var rcsTl = this;
var rcsMode = false;
var rcsPage = 0;
var rcsRow = -1;
var rcsTick = 0;
var rcsRows = ["vib", "camud", "camrl", "aim", "bgm", "se", "sub", "rcs"];
var rcsVols = ["vib_vol", "camud_vol", "camrl_vol", "aim_vol", "bgm_vol", "se_vol", "sub_vol"];
var rcsSaved = [];
var rcsItems = [];
var rcsPages = [];

function rcsCall(code) {
    flash.external.ExternalInterface.call("PlayMenuSoundCue", code);
}

// Items and pages from rcsData.
function rcsParse() {
    var list = rcsData.split("|");
    for (var i = 0; i < list.length; i++) {
        var f = list[i].split("~");
        var it = new Object();
        it.label = f[1];
        it.kind = f[2];
        it.def = Number(f[3]);
        it.choices = f.slice(4);
        it.cur = it.def;
        rcsItems.push(it);
        var last = rcsPages.length - 1;
        if (last < 0 || rcsPages[last].name != f[0]) {
            var pg = new Object();
            pg.name = f[0];
            pg.items = [];
            rcsPages.push(pg);
            last = last + 1;
        }
        rcsPages[last].items.push(i);
    }
}

// Text fields: a label clip's (sprite 30 style: the label sprite at timeline depth 1) and a
// value clip's (a copy of sub_vol: cel, then its "on" sprite at depth 1).
function rcsLabelText(clip, s) {
    var t = clip.getInstanceAtDepth(-16383).str;
    if (t.text != s) t.text = s;
}
function rcsValueText(clip, s) {
    var t = clip.cel.getInstanceAtDepth(-16383).str;
    if (t.text != s) t.text = s;
}
function rcsLabelClip(r) { return rcsTl["but_" + rcsRows[r]]; }
function rcsHit(r, side) { return rcsTl["hit_" + rcsRows[r] + side]; }

// The item shown on row r of the current page, or -1.
function rcsItemAt(r) {
    if (r < 1) return -1;
    var items = rcsPages[rcsPage].items;
    if (r - 1 >= items.length) return -1;
    return items[r - 1];
}

function rcsQuery(idx) {
    rcsCall(RCS_QUERY + idx);
    return Number(flash.external.ExternalInterface.call("ASHUS_GetGameBGMVolume"));
}

// Current values from the host (the F1 menu may have changed them).
function rcsRefresh() {
    for (var r = 1; r < 8; r++) {
        var idx = rcsItemAt(r);
        if (idx >= 0 && rcsItems[idx].kind != "a") {
            var v = rcsQuery(idx);
            if (v >= 0 && v < rcsItems[idx].choices.length) rcsItems[idx].cur = v;
        }
    }
}

// Rows of the current page: unused rows hide and leave the focus grid.
function rcsLoad() {
    for (var r = 1; r < 8; r++) {
        var used = rcsItemAt(r) >= 0;
        rcsLabelClip(r)._visible = used;
        rcsTl["rv" + r]._visible = used;
        rcsHit(r, "").disabled = !used;
        rcsHit(r, "_1").disabled = !used;
        rcsHit(r, "_2").disabled = !used;
    }
    rcsRefresh();
    rcsDraw();
}

function rcsDraw() {
    rcsLabelText(rcsLabelClip(0), RCS_PAGE_LABEL);
    rcsValueText(rcsTl.rv0, rcsPages[rcsPage].name + "  " + (rcsPage + 1) + "/" + rcsPages.length);
    for (var r = 1; r < 8; r++) {
        var idx = rcsItemAt(r);
        if (idx >= 0) {
            var it = rcsItems[idx];
            rcsLabelText(rcsLabelClip(r), it.label);
            rcsValueText(rcsTl["rv" + r], it.choices[it.cur]);
        }
    }
}

function rcsEnter() {
    rcsMode = true;
    rcsTick = 0;
    for (var r = 0; r < 7; r++) {
        rcsSaved[r] = rcsLabelClip(r).getInstanceAtDepth(-16383).str.text;
        rcsTl[rcsVols[r]]._visible = false;
    }
    rcsTl.rv0._visible = true;
    rcsLoad();
    rcsTl.hit_vib.focused = true;
}

function rcsLeave() {
    rcsMode = false;
    for (var r = 0; r < 8; r++) {
        rcsLabelClip(r)._visible = true;
        rcsTl["rv" + r]._visible = false;
        rcsHit(r, "").disabled = false;
        rcsHit(r, "_1").disabled = false;
        rcsHit(r, "_2").disabled = false;
        if (r < 7) {
            rcsTl[rcsVols[r]]._visible = true;
            rcsLabelText(rcsLabelClip(r), rcsSaved[r]);
        }
    }
    rcsLabelText(rcsTl.but_rcs, RCS_LABEL);
    rcsTl.hit_rcs.focused = true;
}

function rcsSet(idx, v) {
    rcsItems[idx].cur = v;
    rcsCall(RCS_CHANGE + idx * 256 + v);
    rcsDraw();
}

// Left/right on row r (dir -1/+1). Toggles wrap, choices stop at their ends.
function rcsStep(r, dir) {
    if (!rcsMode) return;
    if (r == 0) {
        var n = rcsPages.length;
        rcsPage = (rcsPage + dir + n) % n;
        rcsCall(5);
        rcsLoad();
        return;
    }
    var idx = rcsItemAt(r);
    if (idx < 0) return;
    var it = rcsItems[idx];
    if (it.kind == "a") return;
    var count = it.choices.length;
    var v = it.cur + dir;
    if (it.kind == "t") v = (v + count) % count;
    else if (v < 0 || v >= count) return;
    rcsSet(idx, v);
}

// A on row r.
function rcsActivate(r) {
    if (r == 0) { rcsStep(0, 1); return; }
    var idx = rcsItemAt(r);
    if (idx < 0) return;
    var it = rcsItems[idx];
    if (it.kind == "a") {
        rcsCall(RCS_ACTION + idx);  // the host plays select or cancel
        rcsTick = 20;               // its effect shows at the next refresh
        return;
    }
    rcsSet(idx, (it.cur + 1) % it.choices.length);
}

function rcsDefaults() {
    var any = false;
    for (var r = 1; r < 8; r++) {
        var idx = rcsItemAt(r);
        if (idx >= 0 && rcsItems[idx].kind != "a" && rcsItems[idx].cur != rcsItems[idx].def) {
            rcsSet(idx, rcsItems[idx].def);
            any = true;
        }
    }
    if (!any) rcsCall(3);
}

// Focus on row r: the game's own highlight of the label (orig), plus the value copy's.
function rcsFocus(r, orig) {
    orig();
    if (rcsMode) {
        rcsRow = r;
        rcsTl["rv" + r].gotoAndPlay("focus_in");
    }
}
function rcsUnfocus(r, orig) {
    orig();
    if (rcsMode) rcsTl["rv" + r].gotoAndPlay("def");
}

// ---- setup -------------------------------------------------------------------------
rcsParse();

// The Recomp Settings row: label from the Subtitles row, focus grid buttons, and room below.
but_sub.duplicateMovieClip("but_rcs", 200);
but_rcs._x = but_sub._x + RCS_DX;
but_rcs._y = but_sub._y + RCS_DY;
hit_sub.duplicateMovieClip("hit_rcs", 201);
hit_sub_1.duplicateMovieClip("hit_rcs_1", 202);
hit_sub_2.duplicateMovieClip("hit_rcs_2", 203);
hit_rcs._y = RCS_HIT_Y;
hit_rcs_1._y = RCS_HIT_Y;
hit_rcs_2._y = RCS_HIT_Y;
def_vol._y = def_vol._y + RCS_SHIFT;
ok_vol._y = ok_vol._y + RCS_SHIFT;
can_vol._y = can_vol._y + RCS_SHIFT;

// Value text clips, one per row, copies of the Subtitles value placed like the labels.
for (var r = 0; r < 8; r++) {
    sub_vol.duplicateMovieClip("rv" + r, 210 + r);
    var lab = rcsLabelClip(r);
    var rv = rcsTl["rv" + r];
    rv._x = sub_vol._x + (lab._x - but_sub._x);
    rv._y = sub_vol._y + (lab._y - but_sub._y);
    rv._visible = false;
}

function MovFocus_Recomp() {
    mSelectCursor = RCS_CURSOR;
    but_rcs.gotoAndPlay("focus");
    if (bSeInit) rcsCall(5);
    else bSeInit = true;
}
function MovUnFocus_Recomp() { but_rcs.gotoAndPlay("def"); }
function Focus_Recomp_Out() {
    bSeInit = false;
    hit_rcs.focused = true;
}
hit_rcs.addEventListener("focusIn", this, "MovFocus_Recomp");
hit_rcs.addEventListener("focusOut", this, "MovUnFocus_Recomp");
hit_rcs_1.addEventListener("focusIn", this, "Focus_Recomp_Out");
hit_rcs_2.addEventListener("focusIn", this, "Focus_Recomp_Out");

// The game's volume rows change their value when focus reaches their side buttons: not on the page.
rcs_bgm1 = Focus_BGM_Out_1;
rcs_bgm2 = Focus_BGM_Out_2;
rcs_se1 = Focus_SE_Out_1;
rcs_se2 = Focus_SE_Out_2;
Focus_BGM_Out_1 = function () { if (rcsMode) { bSeInit = false; hit_bgm.focused = true; } else rcs_bgm1(); };
Focus_BGM_Out_2 = function () { if (rcsMode) { bSeInit = false; hit_bgm.focused = true; } else rcs_bgm2(); };
Focus_SE_Out_1 = function () { if (rcsMode) { bSeInit = false; hit_se.focused = true; } else rcs_se1(); };
Focus_SE_Out_2 = function () { if (rcsMode) { bSeInit = false; hit_se.focused = true; } else rcs_se2(); };

//@ROWS  (option_menu_as.py expands this: per-row focus wrappers and left/right listeners)

// A, B and the page's own bottom row (Default resets the page, OK and Back leave it).
rcs_push = SelectButton_Push;
SelectButton_Push = function () {
    if (bPush) return;
    if (!rcsMode) {
        if (mSelectCursor == RCS_CURSOR) { rcsCall(1); rcsEnter(); }
        else rcs_push();
        return;
    }
    if (hit_ok.focused || hit_can.focused) { rcsCall(1); rcsLeave(); return; }
    if (hit_def.focused) { rcsDefaults(); return; }
    rcsActivate(rcsRow);
};
rcs_cancel = CancelAction;
CancelAction = function () {
    if (!rcsMode) { rcs_cancel(); return; }
    if (bPush) return;
    rcsCall(3);
    rcsLeave();
};

// Every frame: the texts (the clips' own frame scripts set theirs again) and, now and then,
// the values (the F1 menu can change them while this screen is open).
this.onEnterFrame = function () {
    if (!rcsMode) { rcsLabelText(but_rcs, RCS_LABEL); return; }
    rcsDraw();
    rcsTick = rcsTick + 1;
    if (rcsTick >= 30) { rcsTick = 0; rcsRefresh(); rcsDraw(); }
};
