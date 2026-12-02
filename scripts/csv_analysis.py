import sys
import pandas as pd

# Verifica che sia stato passato il nome del file
if len(sys.argv) < 2:
    print("Uso corretto: python3 csv_analysis.py <percorso_file.csv>")
    sys.exit(1)

file_path = sys.argv[1]

print(f"Caricamento in corso del file: {file_path}...")
df = pd.read_csv(file_path)

print("\n=== INFORMAZIONI GENERALI ===")
print(f"Numero totale di righe: {len(df):,}")
print(f"Colonne presenti: {list(df.columns)}")

# Mostra l'intervallo temporale complessivo del log
if 'timestamp' in df.columns:
    print(f"Inizio log: {df['timestamp'].min()}")
    print(f"Fine log:   {df['timestamp'].max()}")

# Converte la colonna 'valore' in numerico (ignora eventuali stringhe di testo non convertibili come gli allarmi)
df['valore_num'] = pd.to_numeric(df['valore'], errors='coerce')

print("\n=== STATISTICHE PER METRICA (Min, Max, Media) ===")
# Raggruppa per origine, metrica e unità di misura ed estrae le statistiche
if {'metrica', 'valore_num'}.issubset(df.columns):
    # Configurazione di pandas per stampare tutte le righe senza tagliarle
    pd.set_option('display.max_rows', None)
    pd.set_option('display.width', 1000)
    
    summary = df.groupby(['origine', 'metrica', 'unita'])['valore_num'].agg(
        Campioni='count',
        Minimo='min',
        Massimo='max',
        Media='mean'
    ).reset_index()
    
    print(summary.to_string(index=False))
else:
    print("Impossibile raggruppare: colonne 'metrica' o 'valore' mancanti.")
