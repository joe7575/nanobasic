' KV-Store Example for NanoBasic
' Demonstrates the key-value store functionality

' Create a store with capacity for 100 entries, default value -1
store = kvs_create(100, -1)

if store < 0 then
    print "Error: Could not create KV store"
    end
endif

print "KV-Store created with ID: "; store

' Store some values
print "Storing values..."
kvs_set(store, 10, 1000)
kvs_set(store, 20, 2000)
kvs_set(store, 15, 1500)
kvs_set(store, 5, 500)
kvs_set(store, 25, 2500)

' Read values back
print "Reading values:"
print "Key 10 = "; kvs_get(store, 10)
print "Key 20 = "; kvs_get(store, 20)
print "Key 15 = "; kvs_get(store, 15)
print "Key 5 = "; kvs_get(store, 5)
print "Key 25 = "; kvs_get(store, 25)

' Try to read a non-existing key (should return -1)
print "Key 99 (not exists) = "; kvs_get(store, 99)

' Update an existing key
print "Updating key 15 to 9999..."
kvs_set(store, 15, 9999)
print "Key 15 = "; kvs_get(store, 15)

' Use negative keys
kvs_set(store, -100, 42)
print "Key -100 = "; kvs_get(store, -100)

print "Done!"
end
