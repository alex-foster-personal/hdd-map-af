"use strict";
(() => {
  const DATA = JSON.parse(document.getElementById("data").textContent);
  const TYPE_COLORS = {
    video: "#e8896b", audio: "#c99be0", image: "#f0c15c", archive: "#b89b7a", code: "#7fc4a0",
    binary: "#8fb0d8", data: "#72c7cf", document: "#e59ab5", other: "#b9bec6",
  };
  const AGE_STEPS = [[30, "under 30 days", "#e8896b"], [180, "under 6 months", "#f0c15c"],
    [365, "under 1 year", "#7fc4a0"], [Infinity, "older", "#8fb0d8"]];
  const scanTime = Date.parse(DATA.info.scanTime) || Date.now();
  const $ = (id) => document.getElementById(id);
  let view = "treemap", color = "type", selected = null;

  const root = d3.hierarchy(DATA.tree, (d) => d.k);
  root.each((h) => { h.value = h.data.s; });
  let focus = root;

  const size = (b) => {
    const units = ["B", "kB", "MB", "GB", "TB"];
    let i = 0;
    while (b >= 1000 && i < units.length - 1) { b /= 1000; i++; }
    return `${b.toFixed(i ? 1 : 0)} ${units[i]}`;
  };
  const label = (h) => h.data.g ? `(${h.data.f} smaller files)` : h.data.n;
  const path = (h) => h.ancestors().reverse().filter((a) => !a.data.g)
    .map((a) => a.data.n).join("/").replace(/^\/\//, "/");
  const describe = (h) => {
    const d = h.data;
    const lines = [h.data.g ? `${label(h)} in ${path(h.parent)}` : path(h), `${size(d.s)}, ${d.f} ${d.f === 1 ? "file" : "files"}`];
    if (d.m) lines.push(`newest change ${d.m}`);
    if (d.r !== undefined) lines.push(`deleting it would free about ${size(d.r)}`);
    if (d.x) lines.push(`could not be read (${d.x})`);
    return lines.join("\n");
  };
  const fill = (h) => {
    if (color === "type") return TYPE_COLORS[h.data.t] || TYPE_COLORS.other;
    const days = (scanTime - Date.parse(h.data.m)) / 864e5;
    return h.data.m ? AGE_STEPS.find((s) => days < s[0])[2] : TYPE_COLORS.other;
  };

  function select(h) {
    selected = h;
    $("selected").textContent = describe(h);
    $("selected").style.whiteSpace = "pre-line";
    $("copy").hidden = Boolean(h.data.g);
    $("copy").textContent = "Copy path";
    d3.selectAll("#viz rect").classed("sel", (d) => d.source === selected);
  }
  function zoom(h) {
    if (!h || !h.children) return;
    focus = h;
    draw();
  }

  function draw() {
    // the breadcrumbs and legend take space, so fill them before measuring what is left for the map
    const crumbs = d3.select("#crumbs").text("");
    focus.ancestors().reverse().forEach((h, i) => {
      if (i) crumbs.append("span").text(" / ");
      crumbs.append("button").text(label(h)).on("click", () => zoom(h));
    });
    const largest = d3.select("#largest").text("");
    (focus.children || []).slice(0, 25).forEach((h) => {
      largest.append("li").text(`${size(h.data.s)}  ${label(h)}${h.data.d ? "/" : ""}`)
        .on("click", () => select(h))
        .on("dblclick", () => zoom(h));
    });

    const legend = d3.select("#legend").text("");
    const keys = color === "type" ? Object.entries(TYPE_COLORS) : AGE_STEPS.map((s) => [s[1], s[2]]);
    keys.forEach(([name, value]) => {
      legend.append("i").style("background", value);
      legend.append("span").text(name);
    });

    const viz = $("viz");
    const width = viz.clientWidth || 800, height = viz.clientHeight || 600;
    viz.textContent = "";

    // lay out a copy of the focused folder, three levels deep, so deep trees stay fast and readable
    const sub = d3.hierarchy(focus, (h) => (h.depth - focus.depth < 3 ? h.children : null));
    sub.each((n) => { n.value = n.data.data.s; n.source = n.data; });
    if (view === "treemap") {
      d3.treemap().size([width, height]).paddingTop(16).paddingInner(1).round(true)(sub);
    } else {
      d3.partition().size([height, width]).padding(1)(sub);
      sub.each((n) => { [n.x0, n.y0, n.x1, n.y1] = [n.y0, n.x0, n.y1, n.x1]; });
    }

    const svg = d3.select(viz).append("svg").attr("width", width).attr("height", height);
    const cell = svg.selectAll("g").data(sub.descendants()).join("g")
      .attr("transform", (n) => `translate(${n.x0},${n.y0})`);
    cell.append("rect")
      .attr("width", (n) => Math.max(0, n.x1 - n.x0))
      .attr("height", (n) => Math.max(0, n.y1 - n.y0))
      .attr("fill", (n) => fill(n.source))
      .attr("fill-opacity", (n) => (n.source.children ? 0.55 : 1))
      .classed("sel", (n) => n.source === selected)
      .on("click", (event, n) => select(n.source))
      .on("dblclick", (event, n) => zoom(n.source.children ? n.source : n.source.parent))
      .on("mousemove", (event, n) => {
        const tip = $("tip");
        tip.hidden = false;
        tip.textContent = describe(n.source);
        tip.style.left = `${Math.min(event.clientX + 14, window.innerWidth - 430)}px`;
        tip.style.top = `${Math.min(event.clientY + 14, window.innerHeight - 100)}px`;
      })
      .on("mouseleave", () => { $("tip").hidden = true; });
    cell.filter((n) => n.x1 - n.x0 > 40 && n.y1 - n.y0 > 14).append("text")
      .attr("x", 3).attr("y", 12)
      .text((n) => `${label(n.source)} ${size(n.value)}`.slice(0, Math.floor((n.x1 - n.x0) / 6.5)));

    d3.selectAll("#view button").classed("on", function () { return this.dataset.v === view; });
    d3.selectAll("#color button").classed("on", function () { return this.dataset.v === color; });
  }

  $("meta").textContent = `${DATA.root_path}: ${size(DATA.tree.s)}, ${DATA.tree.f} files, scanned ${DATA.info.scanTime || "?"}`;
  if (DATA.unreadable.length) {
    const box = $("unreadable");
    box.hidden = false;
    box.querySelector("summary").textContent = `${DATA.unreadable.length} folders could not be read`;
    DATA.unreadable.slice(0, 200).forEach(([p, why]) => {
      const item = document.createElement("li");
      item.textContent = `${p} (${why})`;
      box.querySelector("ul").append(item);
    });
  }
  d3.selectAll("#view button").on("click", function () { view = this.dataset.v; draw(); });
  d3.selectAll("#color button").on("click", function () { color = this.dataset.v; draw(); });
  $("copy").addEventListener("click", () => {
    navigator.clipboard.writeText(path(selected)).then(
      () => { $("copy").textContent = "Copied"; },
      () => { $("copy").textContent = "Copy failed, select the path above"; });
  });
  document.addEventListener("keydown", (event) => { if (event.key === "Escape") zoom(focus.parent); });
  window.addEventListener("resize", draw);
  draw();
})();
