create table if not exists batteries (
    id uuid primary key,
    label text not null,
    location text not null check (location in ('on_charger', 'off_charger')),
    updated_at timestamptz not null default now()
);

create unique index if not exists batteries_label_lower on batteries (lower(label));

create table if not exists tests (
    id uuid primary key,
    battery_id uuid not null references batteries (id),
    location_at_request text not null,
    status text not null check (status in ('pending', 'passed', 'failed', 'timed_out')),
    instruction text,
    open_circuit_mv integer,
    load_10_ohm_ma integer,
    load_05_ohm_ma integer,
    raw jsonb,
    internal_resistance_milliohm integer,
    resistance_load text,
    requested_at timestamptz not null default now(),
    finished_at timestamptz
);

alter table tests add column if not exists internal_resistance_milliohm integer;
alter table tests add column if not exists resistance_load text;

create unique index if not exists tests_one_pending on tests ((true)) where status = 'pending';
