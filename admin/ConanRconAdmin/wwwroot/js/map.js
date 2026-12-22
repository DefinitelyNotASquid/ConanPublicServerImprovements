// The in-game map with players, beds and a building heatmap. World coordinates map onto the 2048 px map images with
// the same calibration as the ConanSite map (bounds in world units: X west..east, Y south..north, Y down the image).
window.craMap = (() => {
    const size = 2048;
    const maps = {
        "exiled-lands": { image: "maps/exiled-lands.jpg", west: -342832.89094650204, east: 474769.9897119342, south: -445357.30874316936, north: 368713.72950819676 },
        "siptah": { image: "maps/siptah.jpg", west: 1109298.9492385788, east: 2014173.3993231812, south: -400051.4580838323, north: 500990.4580838324 },
    };
    const crs = L.extend({}, L.CRS.Simple, { transformation: new L.Transformation(1, 0, 1, 0) });
    const state = {};

    function toLatLng(config, x, y) {
        const px = (x - config.west) / (config.east - config.west) * size;
        const py = (y - config.south) / (config.north - config.south) * size;
        return [py, px];
    }

    function toWorld(config, latLng) {
        return {
            x: config.west + latLng.lng / size * (config.east - config.west),
            y: config.south + latLng.lat / size * (config.north - config.south),
        };
    }

    function init(elementId, mapKey, dotnet) {
        dispose(elementId);
        const config = maps[mapKey] ?? maps["exiled-lands"];
        const element = document.getElementById(elementId);
        if (!element) return false;
        const bounds = L.latLngBounds([[0, 0], [size, size]]);
        const map = L.map(element, {
            crs, minZoom: -3, maxZoom: 3, zoomSnap: 0.25, zoomDelta: 0.5, attributionControl: false,
            maxBounds: bounds.pad(0.5), maxBoundsViscosity: 0.5,
        });
        L.imageOverlay(config.image, bounds).addTo(map);
        map.fitBounds(bounds);
        const layers = { heat: L.layerGroup().addTo(map), beds: L.layerGroup().addTo(map), players: L.layerGroup().addTo(map) };
        map.on("contextmenu", e => {
            const world = toWorld(config, e.latlng);
            dotnet?.invokeMethodAsync("MapRightClicked", world.x, world.y);
        });
        state[elementId] = { map, config, layers, dotnet };
        new ResizeObserver(() => map.invalidateSize()).observe(element);
        return true;
    }

    function setPlayers(elementId, players) {
        const s = state[elementId];
        if (!s) return;
        s.layers.players.clearLayers();
        for (const p of players) {
            const marker = L.circleMarker(toLatLng(s.config, p.x, p.y), {
                radius: p.selected ? 9 : 7, color: "#04070c", weight: 2, fillColor: p.live ? "#4fd8c4" : "#7d8ea3", fillOpacity: 0.95,
            }).addTo(s.layers.players);
            marker.bindTooltip(p.label, { permanent: true, direction: "right", offset: [8, 0], className: "app-map-label" });
            marker.on("click", () => s.dotnet?.invokeMethodAsync("PlayerClicked", p.id));
        }
    }

    function setBeds(elementId, beds) {
        const s = state[elementId];
        if (!s) return;
        s.layers.beds.clearLayers();
        for (const b of beds) {
            const marker = L.circleMarker(toLatLng(s.config, b.x, b.y), {
                radius: 7, color: "#120d2e", weight: 2, fillColor: b.clan ? "#a493ff" : "#c9bfff", fillOpacity: 0.95,
            }).addTo(s.layers.beds);
            marker.bindTooltip(b.label, { direction: "top" });
            marker.on("click", () => s.dotnet?.invokeMethodAsync("BedClicked", b.id));
        }
        if (beds.length) s.map.fitBounds(L.latLngBounds(beds.map(b => toLatLng(s.config, b.x, b.y))).pad(0.6), { maxZoom: 1 });
    }

    function setHeat(elementId, cells, cellSize) {
        const s = state[elementId];
        if (!s) return;
        s.layers.heat.clearLayers();
        const max = cells.reduce((m, c) => Math.max(m, c.count), 1);
        for (const c of cells) {
            const a = toLatLng(s.config, c.x - cellSize / 2, c.y - cellSize / 2);
            const b = toLatLng(s.config, c.x + cellSize / 2, c.y + cellSize / 2);
            const t = Math.sqrt(c.count / max);
            L.rectangle([a, b], {
                stroke: false, fillColor: `hsl(${Math.round(50 - 50 * t)}, 90%, 50%)`, fillOpacity: 0.25 + 0.5 * t, interactive: true,
            }).bindTooltip(`${c.count} building pieces`).addTo(s.layers.heat);
        }
    }

    function focus(elementId, x, y) {
        const s = state[elementId];
        if (s) s.map.setView(toLatLng(s.config, x, y), 1);
    }

    // A pinned spot (a container from a clan's Contents): amber ring, kept until the page goes.
    function pin(elementId, x, y, label) {
        const s = state[elementId];
        if (!s) return;
        if (s.pin) s.pin.remove();
        s.pin = L.circleMarker(toLatLng(s.config, x, y), { radius: 9, color: '#f2c46b', weight: 3, fillColor: '#e3a33b', fillOpacity: 0.35 })
            .bindTooltip(label || `${Math.round(x)} ${Math.round(y)}`, { permanent: true, direction: 'top', offset: [0, -8] })
            .addTo(s.map);
        s.map.setView(toLatLng(s.config, x, y), 1);
    }
    function dispose(elementId) {
        const s = state[elementId];
        if (s) {
            s.map.remove();
            delete state[elementId];
        }
    }

    return { init, setPlayers, setBeds, setHeat, focus, pin, dispose };
})();
