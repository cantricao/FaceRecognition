package com.example.detectionexample.data.di

import android.content.Context
import androidx.room3.Room
import androidx.sqlite.driver.bundled.BundledSQLiteDriver
import com.example.detectionexample.data.local.FaceRecognitionDatabase
import com.example.detectionexample.data.local.PersonDao
import dagger.Module
import dagger.Provides
import dagger.hilt.InstallIn
import dagger.hilt.android.qualifiers.ApplicationContext
import dagger.hilt.components.SingletonComponent
import kotlinx.coroutines.Dispatchers
import javax.inject.Singleton

@Module
@InstallIn(SingletonComponent::class)
object DatabaseModule {

    @Provides
    @Singleton
    fun provideDatabase(@ApplicationContext context: Context): FaceRecognitionDatabase {
        return Room.databaseBuilder<FaceRecognitionDatabase>(
            context = context,
            name = FaceRecognitionDatabase.DATABASE_NAME
        )
            .setDriver(BundledSQLiteDriver())
            .setQueryCoroutineContext(Dispatchers.IO)
            .fallbackToDestructiveMigration(dropAllTables = true)
            .build()
    }

    @Provides
    fun providePersonDao(database: FaceRecognitionDatabase): PersonDao {
        return database.personDao()
    }
}
