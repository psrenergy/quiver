-- Schema for reporting foreign keys with mixed-case targets, generated columns and shared source columns.
PRAGMA foreign_keys = ON;

CREATE TABLE Configuration (
    id INTEGER PRIMARY KEY,
    label TEXT UNIQUE NOT NULL
) STRICT;

CREATE TABLE Plant (
    id INTEGER PRIMARY KEY,
    label TEXT UNIQUE NOT NULL
) STRICT;

CREATE TABLE Site (
    id INTEGER PRIMARY KEY,
    label TEXT UNIQUE NOT NULL
) STRICT;

CREATE TABLE Meter (
    id INTEGER PRIMARY KEY,
    label TEXT UNIQUE NOT NULL,
    external_id INTEGER UNIQUE,
    site_id INTEGER GENERATED ALWAYS AS (external_id) STORED
                    REFERENCES Site(id) ON DELETE CASCADE ON UPDATE CASCADE,
    shared_id INTEGER REFERENCES pLaNt(id) ON DELETE SET NULL ON UPDATE CASCADE
                      REFERENCES Site(id) ON DELETE CASCADE ON UPDATE CASCADE,
    category INTEGER,
    UNIQUE (id, category)
) STRICT;

CREATE TABLE Meter_vector_samples (
    id INTEGER REFERENCES Meter(id) ON DELETE CASCADE ON UPDATE CASCADE
               REFERENCES Meter(external_id) ON DELETE CASCADE ON UPDATE CASCADE
               REFERENCES Site(id) ON DELETE CASCADE ON UPDATE CASCADE,
    vector_index INTEGER,
    reading REAL,
    category_id INTEGER,
    PRIMARY KEY (id, vector_index),
    FOREIGN KEY (id, category_id) REFERENCES Meter(id, category) ON DELETE CASCADE ON UPDATE CASCADE
) STRICT;
