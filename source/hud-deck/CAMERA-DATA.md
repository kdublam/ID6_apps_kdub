# HUD-Deck camera data

The country picker contains 124 countries and 72,547 distinct records: 71,657 fixed speed cameras, 770 red light cameras and 120 average speed camera points. The build merges the supplied speedcams.world worldwide CSV with the original Ukrainian police camera list (426 directional records), plus Toronto's official red light camera points. Nearby records of the same camera type are deduplicated, preferring the official source with known direction and speed limit. Camera coordinates without a published speed limit still alert.

The supplied Uniden R4/R8 database reports 13,365 records in its clear footer, with an AEUS identifier for the AES-128-encoded body. No verified plaintext export was available. A readable export is required to merge its coordinates.

Database attribution: © OpenStreetMap contributors, ODbL 1.0 (https://www.openstreetmap.org/copyright), via https://speedcams.world. Ukrainian Patrol Police camera list and OSM direction enrichment: https://patrolpolice.gov.ua/automatic_fixation/informatsiya-pro-vstanovleni-kaf/. City of Toronto, Red Light Cameras, Open Government Licence – Toronto: https://open.toronto.ca/dataset/red-light-cameras/; https://open.toronto.ca/open-data-license/.

Rebuild with `python3 build-cameras.py world-all.csv extended/plugin/cameras.txt extended/plugin/cameras --toronto-json toronto-red.json`, then `python3 generate-menu.py`. The Toronto GeoJSON endpoint is https://gis.toronto.ca/arcgis/rest/services/cot_geospatial2/MapServer/25/query?where=1%3D1&outFields=*&outSR=4326&f=geojson.
