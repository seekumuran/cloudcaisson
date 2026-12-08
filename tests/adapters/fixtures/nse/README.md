# Synthetic NSE bhavcopy fixtures

Every row here is **invented** for tests: the symbols (ALPHA, BRAVO, ...), ISINs, prices and
volumes do not describe real securities, and no file was derived from NSE data. They only
reproduce the two column layouts of the NSE Capital Market bhavcopy:

- `BhavCopy_NSE_CM_0_0_0_20250102_F_0000.csv` - UDiFF layout (NSE, since July 2024)
- `cm03JAN2025bhav.csv` - the older `cm<DD><MON><YYYY>bhav.csv` layout
- `constituents.csv` - an index constituents list (Company Name, Industry, Symbol, Series, ISIN Code)

Real NSE files are licensed by NSE Data & Analytics and are never committed (see .gitignore).
