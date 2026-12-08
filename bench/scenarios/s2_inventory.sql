SELECT 'CHECK', string_agg(idoctyp || '=' || n, ' ' ORDER BY idoctyp) FROM
  (SELECT idoctyp, count(*) AS n FROM sap_idoc_read_control('{D}/archive/*/*/*/*.idoc') GROUP BY idoctyp);
