-- Additive block-forensics columns for every pool's blocks_<pool> table.
--
-- These columns are C-owned (spc_ prefix) and nullable with no defaults, so the
-- Go pool, its migrator and the dashboard keep working unchanged. Apply once
-- per database, as a role that owns the tables (idempotent):
--
--   sudo -u postgres psql -d spiralstratum -f deploy/sql/block-forensics.sql
--
-- The pool keeps running if this is not applied: forensic writes log one
-- warning and are skipped. Rows created before the migration keep a NULL
-- spc_found_at; the API falls back to interpreting the legacy `created`
-- TIMESTAMP in the session timezone.

DO $$
DECLARE
    t text;
BEGIN
    FOR t IN
        SELECT tablename FROM pg_tables
        WHERE schemaname = current_schema() AND tablename ~ '^blocks_'
    LOOP
        EXECUTE format('ALTER TABLE %I ADD COLUMN IF NOT EXISTS spc_prevhash VARCHAR(64)', t);
        EXECUTE format('ALTER TABLE %I ADD COLUMN IF NOT EXISTS spc_ntime BIGINT', t);
        EXECUTE format('ALTER TABLE %I ADD COLUMN IF NOT EXISTS spc_template_id VARCHAR(64)', t);
        EXECUTE format('ALTER TABLE %I ADD COLUMN IF NOT EXISTS spc_found_at TIMESTAMPTZ', t);
        EXECUTE format('ALTER TABLE %I ADD COLUMN IF NOT EXISTS spc_submit_started TIMESTAMPTZ', t);
        EXECUTE format('ALTER TABLE %I ADD COLUMN IF NOT EXISTS spc_submit_finished TIMESTAMPTZ', t);
        EXECUTE format('ALTER TABLE %I ADD COLUMN IF NOT EXISTS spc_submit_result TEXT', t);
        EXECUTE format('ALTER TABLE %I ADD COLUMN IF NOT EXISTS spc_submit_error TEXT', t);
        EXECUTE format('ALTER TABLE %I ADD COLUMN IF NOT EXISTS spc_submit_attempts INTEGER', t);
        EXECUTE format('ALTER TABLE %I ADD COLUMN IF NOT EXISTS spc_submitted_node VARCHAR(64)', t);
        EXECUTE format('COMMENT ON COLUMN %I.spc_prevhash IS %L', t,
                       'prevhash hashed in the header (Stratum wire order), C forensic column');
        EXECUTE format('COMMENT ON COLUMN %I.spc_ntime IS %L', t,
                       'header ntime of the submitted block, C forensic column');
        EXECUTE format('COMMENT ON COLUMN %I.spc_template_id IS %L', t,
                       'GBT job id the block was assembled from, C forensic column');
        EXECUTE format('COMMENT ON COLUMN %I.spc_found_at IS %L', t,
                       'absolute find time (TIMESTAMPTZ), C forensic column');
        EXECUTE format('COMMENT ON COLUMN %I.spc_submit_result IS %L', t,
                       'exact submitblock BIP22 result string (NULL: no answer, empty: node returned null), C forensic column');
        EXECUTE format('COMMENT ON COLUMN %I.spc_submit_error IS %L', t,
                       'RPC/transport error text when submitblock had no node answer, C forensic column');
        RAISE NOTICE 'block forensics: %', t;
    END LOOP;
END
$$;
